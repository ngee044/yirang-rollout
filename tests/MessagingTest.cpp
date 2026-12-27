#include <gtest/gtest.h>

#include "SqsMessageConsumer.h"
#include "SqsMessagePublisher.h"
#include "LoopbackListener.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <future>
#include <string>
#include <thread>
#include <vector>

using namespace Messaging;

namespace
{
	auto environment(const char* name) -> std::string
	{
		const char* value = std::getenv(name);

		return (value == nullptr) ? std::string() : std::string(value);
	}

	auto local_options(void) -> QueueOptions
	{
		QueueOptions options;
		options.endpoint = "http://127.0.0.1:1";
		options.access_key = "test";
		options.secret_key = "test";

		return options;
	}
}

TEST(MessagingTest, ConsumerRefusesToStartWithoutHandler)
{
	auto options = local_options();
	options.queue_url = "http://127.0.0.1:1/000000000000/yirang-test";

	SqsMessageConsumer consumer(options);

	const auto result = consumer.start();

	ASSERT_FALSE(result.has_value());
	EXPECT_NE(result.error().find("handler"), std::string::npos);
	EXPECT_FALSE(consumer.running());
}

TEST(MessagingTest, ConsumerRequiresQueueUrl)
{
	SqsMessageConsumer consumer(local_options());

	const auto registered = consumer.handler([](const std::string&) -> std::expected<void, std::string> { return {}; });
	ASSERT_TRUE(registered.has_value()) << (registered.has_value() ? "" : registered.error());

	const auto result = consumer.start();

	ASSERT_FALSE(result.has_value());
	EXPECT_NE(result.error().find("queue_url"), std::string::npos);
}

TEST(MessagingTest, ConsumerRejectsNullHandler)
{
	SqsMessageConsumer consumer(local_options());

	const auto result = consumer.handler(nullptr);

	ASSERT_FALSE(result.has_value());
	EXPECT_NE(result.error().find("null"), std::string::npos);
}

TEST(MessagingTest, ConsumerStopIsSafeBeforeStart)
{
	SqsMessageConsumer consumer(local_options());

	EXPECT_NO_THROW(consumer.stop());
	EXPECT_FALSE(consumer.running());
}

TEST(MessagingTest, PublisherRejectsEmptyArguments)
{
	SqsMessagePublisher publisher(local_options());

	const auto no_queue = publisher.send("", "{}");
	ASSERT_FALSE(no_queue.has_value());
	EXPECT_NE(no_queue.error().find("queue_url"), std::string::npos);

	const auto no_body = publisher.send("http://127.0.0.1:1/q", "");
	ASSERT_FALSE(no_body.has_value());
	EXPECT_NE(no_body.error().find("body"), std::string::npos);
}

TEST(MessagingTest, OptionsAreRetained)
{
	auto options = local_options();
	options.queue_url = "http://127.0.0.1:1/q";
	options.wait_time_seconds = 5;
	options.visibility_timeout_seconds = 60;

	const SqsMessageConsumer consumer(options);

	EXPECT_EQ(consumer.options().queue_url, options.queue_url);
	EXPECT_EQ(consumer.options().wait_time_seconds, 5);
	EXPECT_EQ(consumer.options().visibility_timeout_seconds, 60);
}

TEST(MessagingTest, IdlePollWaitsForTheResponseOnOneConnection)
{
	TestSupport::LoopbackListener listener;
	auto options = local_options();
	options.endpoint = std::format("http://127.0.0.1:{}", listener.port());
	options.queue_url = options.endpoint + "/000000000000/yirang-test";
	options.wait_time_seconds = 5;

	SqsMessageConsumer consumer(options);
	ASSERT_TRUE(consumer
					.handler([](const std::string&) -> std::expected<void, std::string> { return {}; })
					.has_value());
	ASSERT_TRUE(consumer.start().has_value());

	std::vector<TestSupport::Socket> connections;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
	while (std::chrono::steady_clock::now() < deadline)
	{
		if (const auto client = listener.next(); client != TestSupport::kInvalidSocket)
		{
			connections.push_back(client);
		}
	}

	listener.close();
	auto stopping = std::async(std::launch::async, [&consumer](void) { consumer.stop(); });
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	for (const auto client : connections)
	{
		TestSupport::send_response(client, "HTTP/1.1 200 OK\r\nContent-Type: application/x-amz-json-1.0\r\nContent-Length: 2\r\n\r\n{}");
		TestSupport::close_socket(client);
	}
	stopping.get();

	EXPECT_EQ(connections.size(), 1U);
}

TEST(MessagingIntegrationTest, PublishedMessageReachesConsumer)
{
	const auto endpoint = environment("YIRANG_TEST_SQS_ENDPOINT");
	const auto queue_url = environment("YIRANG_TEST_SQS_QUEUE_URL");

	if (endpoint.empty() || queue_url.empty())
	{
		GTEST_SKIP() << "YIRANG_TEST_SQS_ENDPOINT / YIRANG_TEST_SQS_QUEUE_URL 이 없어 건너뜁니다 (tests/e2e/run_integration.sh 로 실행)";
	}

	QueueOptions options;
	options.endpoint = endpoint;
	options.queue_url = queue_url;
	options.access_key = "test";
	options.secret_key = "test";
	options.wait_time_seconds = 5;

	const auto message = std::format(R"({{"command":"current_status","payload":{{"request_id":"{}"}}}})", std::chrono::steady_clock::now().time_since_epoch().count());
	std::atomic<bool> received{ false };
	SqsMessageConsumer consumer(options);
	ASSERT_TRUE(consumer
					.handler(
						[&message, &received](const std::string& body) -> std::expected<void, std::string>
						{
							if (body == message)
							{
								received.store(true);
							}
							return {};
						})
					.has_value());
	ASSERT_TRUE(consumer.start().has_value());

	SqsMessagePublisher publisher(options);
	const auto sent = publisher.send(queue_url, message);
	ASSERT_TRUE(sent.has_value()) << (sent.has_value() ? "" : sent.error());

	for (int attempt = 0; attempt < 100 && !received.load(); ++attempt)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}

	consumer.stop();

	EXPECT_TRUE(received.load());
}

TEST(MessagingTest, TlsVerificationIsOptOutOnly)
{
	QueueOptions options;

	EXPECT_FALSE(options.allow_insecure_tls);

	options.queue_url = "https://queue.internal:9324/q";
	options.endpoint = "https://queue.internal:9324";
	options.allow_insecure_tls = true;

	const SqsMessageConsumer consumer(options);

	EXPECT_TRUE(consumer.options().allow_insecure_tls);
}
