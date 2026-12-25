#pragma once

#include <aws/core/client/ClientConfiguration.h>

#include <string>

namespace AwsRuntime
{
	auto configuration(const std::string& region, const std::string& endpoint, bool allow_insecure_tls) -> Aws::Client::ClientConfiguration;
}
