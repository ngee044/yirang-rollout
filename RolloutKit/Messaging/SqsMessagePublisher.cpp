#include "SqsMessagePublisher.h"

#include "AWSSQSPublisher.h"

#include "AwsConfiguration.h"

#include <format>

using namespace AWSService;

namespace Messaging
{
	SqsMessagePublisher::SqsMessagePublisher(const QueueOptions& options) : publisher_(nullptr)
	{

		const auto configuration = AwsRuntime::configuration(options.region, options.endpoint, options.allow_insecure_tls);

		if (!options.access_key.empty())
		{
			publisher_ = std::make_unique<AWSSQSPublisher>(options.access_key, options.secret_key, configuration);
		}
		else
		{
			publisher_ = std::make_unique<AWSSQSPublisher>(configuration);
		}
	}

	SqsMessagePublisher::~SqsMessagePublisher(void) = default;

	auto SqsMessagePublisher::send(const std::string& queue_url, const std::string& body) -> std::expected<void, std::string>
	{
		if (queue_url.empty())
		{
			return std::unexpected("queue_url is required");
		}

		if (body.empty())
		{
			return std::unexpected("message body is empty");
		}

		auto sent = publisher_->send_message_to(Aws::String(queue_url.c_str()), Aws::String(body.c_str()), Aws::String(""));
		if (!sent)
		{
			return std::unexpected(std::format("cannot send to '{}': {}", queue_url, sent.error()));
		}

		return {};
	}
}
