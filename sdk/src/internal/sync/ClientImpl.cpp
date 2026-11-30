
#include "ClientImpl.h"
#include "ResponseCheckerExecuteMiddleware.h"
#include "RetryerExecuteMiddleware.h"
#include "SignerExecuteMiddleware.h"
#include "alibabacloud/oss2/Error.h"
#include "alibabacloud/oss2/credentials/CredentialsProvider.h"
#include "alibabacloud/oss2/utils/Executor.h"
#include "src/internal/OSSUtils.h"
#include "src/transport/HttpTransportFactory.h"
#include "src/utils/Utils.h"

#include <cstring>
#include <ctime>
#include <set>

namespace alibabacloud {
namespace oss2 {
namespace internal {

namespace {

// The longest validity period an OSS V4 presigned URL may carry, in seconds.
constexpr std::time_t kMaxPresignV4Duration = 7 * 24 * 60 * 60;

} // namespace

ClientImpl::ClientImpl(const struct ClientConfiguration& config, const ClientOptionsFns& fns)
    : disableState_(std::make_shared<DisableState>()), executor_(config.executor) {
    ClientOptionsFns allFns;
    allFns.reserve(fns.size() + 1);
    allFns.push_back([&config, s = disableState_](ClientOptions& opts) {
        if (config.httpTransport != nullptr) {
            opts.httpTransport = config.httpTransport;
        } else {
            auto httpConfig = HttpTransportOptions();
            httpConfig.connectTimeout = config.connectTimeout;
            httpConfig.readWriteTimeout = config.readWriteTimeout;
            httpConfig.insecureSkipVerify = config.insecureSkipVerify;
            httpConfig.enabledRedirect = config.enabledRedirect;
            httpConfig.proxyHost = config.proxyHost;
            httpConfig.isRequestDisabled = [s]() { return s->flag.load(); };
            opts.httpTransport = transport::HttpTransportFactory::create(httpConfig);
        }
    });
    allFns.insert(allFns.end(), fns.begin(), fns.end());
    init(config, allFns);

    auto clientWaitFor = [s = disableState_](std::chrono::milliseconds delay) -> bool {
        std::unique_lock<std::mutex> lk(s->mu);
        s->cv.wait_for(lk, delay, [&s]() { return s->flag.load(); });
        return s->flag.load();
    };

    executeStack_ =
        std::make_unique<ExecuteStack>([transport = options_.httpTransport]() -> std::unique_ptr<ExecuteMiddleware> {
            return std::make_unique<TransportExecuteMiddleware>(transport);
        });

    executeStack_->Push(
        [retryer = options_.retryer, clientWaitFor = std::move(clientWaitFor)](
            std::unique_ptr<ExecuteMiddleware> handle) -> std::unique_ptr<ExecuteMiddleware> {
            return std::make_unique<RetryerExecuteMiddleware>(std::move(handle), retryer, clientWaitFor);
        },
        "Retryer");

    executeStack_->Push(
        [signer = options_.signer, provider = options_.credentialsProvider](
            std::unique_ptr<ExecuteMiddleware> handle) -> std::unique_ptr<ExecuteMiddleware> {
            return std::make_unique<SignerExecuteMiddleware>(std::move(handle), signer, provider);
        },
        "Signer");

    executeStack_->Push(
        [](std::unique_ptr<ExecuteMiddleware> handle) -> std::unique_ptr<ExecuteMiddleware> {
            return std::make_unique<ResponseCheckerExecuteMiddleware>(std::move(handle));
        },
        "ResponseChecker");

    executeStack_->Apply();
}

OperationResult ClientImpl::Execute(const OperationInput& input, const OperationOptions* opts,
                                    const OperationInnerOptions* innerOpts) {
    ExecuteContext context;

    if (disableState_->flag.load()) {
        return OperationError(make_error_code(ClientErrorCode::OperationCanceled),
                              {{"Code", "RequestDisabled"}, {"Message", "Request disabled by client"}});
    }

    if (innerOptions_.initError) {
        return OperationError(innerOptions_.initError, innerOptions_.initErrorFields);
    }

    verifyOperation(input, context);
    if (context.errorContext.error) {
        return OperationError(context.errorContext.error, std::move(context.errorContext.errorFields));
    }

    applyOperationOptions(context, opts, innerOpts);

    auto request = applyOperationInput(context, input);
    if (context.errorContext.error) {
        return OperationError(context.errorContext.error, std::move(context.errorContext.errorFields));
    }

    applyOther(context, request, innerOpts);

    auto response = executeStack_->Execute(request, context);

    if (context.errorContext.error || response == nullptr) {
        auto ret = OperationError{input.opName, std::move(request->method), std::move(request->uri),
                                  context.errorContext.error, std::move(context.errorContext.errorFields)};
        if (response != nullptr) {
            ret.setResponseResult(static_cast<int>(response->statusCode), std::move(response->headers),
                                  std::move(context.errorContext.snapshot));
        }
        return ret;
    }

    return OperationOutput{
        static_cast<int>(response->statusCode),
        std::move(response->headers),
        std::move(response->body),
    };
}

PresignInnerResult ClientImpl::Presign(const OperationInput& input, const OperationOptions* opts) {
    ExecuteContext context;

    if (innerOptions_.initError) {
        return OperationError(innerOptions_.initError, innerOptions_.initErrorFields);
    }

    verifyOperation(input, context);
    if (context.errorContext.error) {
        return OperationError(context.errorContext.error, std::move(context.errorContext.errorFields));
    }

    if (options_.credentialsProvider == nullptr) {
        return OperationError(CredentialsErrorCode::ProviderNull,
                              {{"Code", "IllegalArgument"}, {"Message", "Credentials provider is null."}});
    }

    applyOperationOptions(context, opts, nullptr);

    auto request = applyOperationInput(context, input);
    if (context.errorContext.error) {
        return OperationError(context.errorContext.error, std::move(context.errorContext.errorFields));
    }

    applyOther(context, request, nullptr);

    HeaderCollection signedHeaders;

    for (;;) {
        auto* provider = options_.credentialsProvider.get();
        if (provider->getAuthType() == CredentialsProvider::AuthType::ANONYMOUS) {
            break;
        }

        Credentials cred = provider->getCredentials();

        if (!cred.hasKeys()) {
            auto code = cred.isErrorRetryable() ? CredentialsErrorCode::FetchError : CredentialsErrorCode::Empty;
            updateError(context, code, "CredentialsError", cred.getError().value_or("Credentials is null or empty."));
            break;
        }

        context.signingContext.credentials = std::move(cred);
        context.signingContext.request = request.get();
        context.signingContext.authMethodQuery = true;

        if (!options_.signer->sign(context.signingContext)) {
            updateError(context, SignerErrorCode::SignFailed, "SignatureError",
                        "The signer encountered an error while signing.");
            break;
        }

        const bool isV4 = options_.signer->getName().find("v4") != std::string::npos;
        std::set<std::string, caseInsensitiveLess> additionalKeys;
        if (isV4) {
            for (const auto& k : options_.additionalHeaders) {
                additionalKeys.emplace(k);
            }

            const auto validDuration =
                context.signingContext.expirationInEpoch - context.signingContext.signTimeInEpoch;

            // Reject a V4 presigned URL whose validity period is longer than seven days.
            if (validDuration > kMaxPresignV4Duration) {
                updateError(context, ClientErrorCode::ArgumentInvalid, "ArgumentInvalid",
                            "Presign expiration should not be greater than 604800 seconds (seven days).");
                break;
            }
        }

        for (auto& [k, v] : request->headers) {
            const auto low = utils::ToLower(k.c_str());
            if (low == "content-type" || low == "content-md5" || (std::strncmp(low.c_str(), "x-oss-", 6) == 0)
                || (additionalKeys.find(low) != additionalKeys.end())) {
                signedHeaders.emplace(k, v);
            }
        }

        break;
    }

    if (context.errorContext.error) {
        return OperationError{input.opName, std::move(request->method), std::move(request->uri),
                              context.errorContext.error, std::move(context.errorContext.errorFields)};
    }
    return PresignInnerOutput{std::move(request->uri), request->method, context.signingContext.expirationInEpoch,
                              std::move(signedHeaders)};
}

bool ClientImpl::hasExecutor() const {
    return executor_ != nullptr;
}

void ClientImpl::executeTask(std::function<void()> task) {
    executor_->execute(std::move(task));
}

void ClientImpl::disableRequest() {
    disableState_->flag.store(true);
    disableState_->cv.notify_all();
}

void ClientImpl::enableRequest() {
    disableState_->flag.store(false);
}

} // namespace internal
} // namespace oss2
} // namespace alibabacloud
