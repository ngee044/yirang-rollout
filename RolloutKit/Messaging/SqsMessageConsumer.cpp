#include "SqsMessageConsumer.h"

#include "AWSSQSConsumer.h"

#include "AwsConfiguration.h"

using namespace AWSService;

namespace Messaging
{
	namespace
	{
		constexpr int kResponseMarginSeconds = 10;

		auto make_consumer_config(const QueueOptions& options) -> AWSSQSConsumerConfig
		{
			AWSSQSConsumerConfig config;
			config.wait_time_seconds = options.wait_time_seconds;
			config.visibility_timeout = options.visibility_timeout_seconds;
			config.max_number_of_messages = options.max_number_of_messages;

			return config;
		}
	}

	SqsMessageConsumer::SqsMessageConsumer(const QueueOptions& options) : options_(options), consumer_(nullptr), handler_registered_(false)
	{
		auto configuration = AwsRuntime::configuration(options_.region, options_.endpoint, options_.allow_insecure_tls);
		configuration.requestTimeoutMs = (options_.wait_time_seconds + kResponseMarginSeconds) * 1000;
		const auto consume_config = make_consumer_config(options_);

		if (!options_.access_key.empty())
		{
			consumer_ = std::make_unique<AWSSQSConsumer>(options_.access_key, options_.secret_key, configuration, consume_config);
		}
		else
		{
			consumer_ = std::make_unique<AWSSQSConsumer>(configuration, consume_config);
		}

		consumer_->sqs_url(options_.queue_url);
	}

	SqsMessageConsumer::~SqsMessageConsumer(void) { stop(); }

	auto SqsMessageConsumer::options(void) const -> QueueOptions { return options_; }

	auto SqsMessageConsumer::handler(Handler value) -> std::expected<void, std::string>
	{
		if (value == nullptr)
		{
			return std::unexpected("handler is null");
		}

		if (running())
		{
			return std::unexpected("handler cannot be replaced while running");
		}

		auto registered = consumer_->register_consume_handler(std::move(value));
		if (!registered)
		{
			return std::unexpected(registered.error());
		}

		handler_registered_ = true;

		return {};
	}

	auto SqsMessageConsumer::start(void) -> std::expected<void, std::string>
	{
		if (running())
		{
			return std::unexpected("consumer is already running");
		}

		if (options_.queue_url.empty())
		{
			return std::unexpected("queue_url is required");
		}

		if (!handler_registered_)
		{
			return std::unexpected("handler must be registered before start");
		}

		auto started = consumer_->start();
		if (!started)
		{
			return std::unexpected(started.error());
		}

		auto consuming = consumer_->start_consume();
		if (!consuming)
		{
			consumer_->stop();

			return std::unexpected(consuming.error());
		}

		return {};
	}

	auto SqsMessageConsumer::stop(void) -> void
	{
		if (consumer_ == nullptr)
		{
			return;
		}

		(void)consumer_->stop_consume();
		consumer_->stop();
	}

	auto SqsMessageConsumer::running(void) const -> bool { return (consumer_ != nullptr) && consumer_->is_running(); }
}
