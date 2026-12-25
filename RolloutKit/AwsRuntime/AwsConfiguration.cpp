#include "AwsConfiguration.h"

#include <aws/core/Aws.h>
#include <aws/core/client/RetryStrategy.h>

namespace AwsRuntime
{
	namespace
	{
		class Runtime
		{
		public:
			Runtime(void) { Aws::InitAPI(options_); }
			~Runtime(void) { Aws::ShutdownAPI(options_); }
			Runtime(const Runtime&) = delete;
			auto operator=(const Runtime&) -> Runtime& = delete;

		private:
			Aws::SDKOptions options_;
		};
	}

	auto configuration(const std::string& region, const std::string& endpoint, bool allow_insecure_tls) -> Aws::Client::ClientConfiguration
	{
		static Runtime runtime;

		Aws::Client::ClientConfiguration client;
		client.region = region.c_str();
		if (!endpoint.empty())
		{
			client.endpointOverride = endpoint.c_str();
		}
		client.verifySSL = !allow_insecure_tls;
		client.retryStrategy = Aws::MakeShared<Aws::Client::StandardRetryStrategy>("yirang", 3);
		return client;
	}
}
