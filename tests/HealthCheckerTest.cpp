#include <gtest/gtest.h>

#include "HealthChecker.h"
#include "NetworkProbe.h"
#include "NativeProcess.h"
#ifdef _WIN32
#include "WindowsFixture.h"
#endif
#include "ProcessProbe.h"

#include <atomic>
#include <chrono>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "LoopbackListener.h"

using namespace Health;
using namespace Process;

namespace
{
	class ScriptedProbe : public IHealthProbe
	{
	public:
		explicit ScriptedProbe(std::vector<bool> results) : results_(std::move(results)) {}

		auto probe(void) -> std::expected<void, std::string> override
		{
			if (index_ >= results_.size())
			{
				return std::unexpected("scripted probe exhausted");
			}

			const bool succeed = results_[index_++];

			return succeed ? std::expected<void, std::string>{} : std::unexpected("scripted failure");
		}

	private:
		std::vector<bool> results_;
		size_t index_{ 0 };
	};

	class LocalServer
	{
	public:
		explicit LocalServer(std::optional<std::string> http_response = std::nullopt)
		{
			if (http_response != std::nullopt)
			{
				worker_ = std::thread(&LocalServer::serve, this, http_response.value());
			}
		}

		~LocalServer(void) { close(); }

		auto port(void) const -> uint16_t { return listener_.port(); }

		auto close(void) -> void
		{
			running_ = false;
			if (worker_.joinable())
			{
				worker_.join();
			}
			listener_.close();
		}

	private:
		auto serve(const std::string& response) -> void
		{
			while (running_)
			{
				const auto client = listener_.next();
				if (client == TestSupport::kInvalidSocket)
				{
					continue;
				}
				char discard[1024] = {};
				(void)::recv(client, discard, sizeof(discard), 0);
				TestSupport::send_response(client, response);

				TestSupport::close_socket(client);
			}
		}

		TestSupport::LoopbackListener listener_;
		std::atomic<bool> running_{ true };
		std::thread worker_;
	};

	auto http_response(int status, const std::string& reason, const std::string& body) -> std::string
	{
		return std::format("HTTP/1.1 {} {}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}", status, reason, body.size(), body);
	}
}

TEST(HealthCheckerTest, HealthyOnlyAfterSuccessThreshold)
{
	HealthCheckSpec spec;
	spec.success_threshold = 3;
	spec.failure_threshold = 2;

	HealthChecker checker(spec, std::make_shared<ScriptedProbe>(std::vector<bool>{ true, true, true }));

	EXPECT_EQ(checker.evaluate(), HealthState::Unknown);
	EXPECT_EQ(checker.evaluate(), HealthState::Unknown);
	EXPECT_EQ(checker.evaluate(), HealthState::Healthy);
	EXPECT_EQ(checker.consecutive_successes(), 3);
}

TEST(HealthCheckerTest, UnhealthyOnlyAfterFailureThreshold)
{
	HealthCheckSpec spec;
	spec.success_threshold = 1;
	spec.failure_threshold = 3;

	HealthChecker checker(spec, std::make_shared<ScriptedProbe>(std::vector<bool>{ false, false, false }));

	EXPECT_EQ(checker.evaluate(), HealthState::Unknown);
	EXPECT_EQ(checker.evaluate(), HealthState::Unknown);
	EXPECT_EQ(checker.evaluate(), HealthState::Unhealthy);
	ASSERT_TRUE(checker.last_error().has_value());
	EXPECT_EQ(checker.last_error().value(), "scripted failure");
}

TEST(HealthCheckerTest, StreaksResetOnOppositeResult)
{
	HealthCheckSpec spec;
	spec.success_threshold = 3;
	spec.failure_threshold = 3;

	HealthChecker checker(spec, std::make_shared<ScriptedProbe>(std::vector<bool>{ true, true, false, true }));

	checker.evaluate();
	checker.evaluate();
	EXPECT_EQ(checker.consecutive_successes(), 2);

	checker.evaluate();
	EXPECT_EQ(checker.consecutive_successes(), 0);
	EXPECT_EQ(checker.consecutive_failures(), 1);

	checker.evaluate();
	EXPECT_EQ(checker.consecutive_successes(), 1);
	EXPECT_EQ(checker.consecutive_failures(), 0);
	EXPECT_EQ(checker.state(), HealthState::Unknown);
}

TEST(HealthCheckerTest, NonPositiveThresholdsAreClampedToOne)
{
	HealthCheckSpec spec;
	spec.success_threshold = 0;
	spec.failure_threshold = -2;

	HealthChecker checker(spec, std::make_shared<ScriptedProbe>(std::vector<bool>{ true }));

	EXPECT_EQ(checker.spec().success_threshold, 1);
	EXPECT_EQ(checker.spec().failure_threshold, 1);
	EXPECT_EQ(checker.evaluate(), HealthState::Healthy);
}

TEST(HealthCheckerTest, ResetClearsAccumulatedState)
{
	HealthCheckSpec spec;
	spec.success_threshold = 1;

	HealthChecker checker(spec, std::make_shared<ScriptedProbe>(std::vector<bool>{ true }));
	checker.evaluate();
	ASSERT_EQ(checker.state(), HealthState::Healthy);

	checker.reset();

	EXPECT_EQ(checker.state(), HealthState::Unknown);
	EXPECT_EQ(checker.consecutive_successes(), 0);
	EXPECT_FALSE(checker.last_error().has_value());
}

TEST(HealthCheckerTest, ProcessProbeFollowsProcessLifetime)
{
	auto supervisor = std::make_shared<NativeProcessSupervisor>();

#ifdef _WIN32
	const auto handle = supervisor->start({ TestSupport::fixture_path(), { "wait" }, "", {} });
#else
	const auto handle = supervisor->start({ "/bin/sh", { "-c", "sleep 30" }, "", {} });
#endif
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());

	ProcessProbe probe(supervisor, handle.value());
	EXPECT_TRUE(probe.probe().has_value());

	ASSERT_TRUE(supervisor->stop(handle.value(), std::chrono::seconds(2)).has_value());

	const auto after_stop = probe.probe();
	EXPECT_FALSE(after_stop.has_value());
}

TEST(HealthCheckerTest, TcpProbeDetectsOpenAndClosedPort)
{
	HealthCheckSpec spec;
	spec.kind = CheckKind::Tcp;
	spec.timeout = std::chrono::milliseconds(1000);

	LocalServer server;
	spec.port = server.port();

	NetworkProbe open_probe(spec);
	EXPECT_TRUE(open_probe.probe().has_value());

	server.close();

	NetworkProbe closed_probe(spec);
	EXPECT_FALSE(closed_probe.probe().has_value());
}

TEST(HealthCheckerTest, HttpProbeChecksStatusCode)
{
	LocalServer server(http_response(200, "OK", "ready"));

	HealthCheckSpec spec;
	spec.kind = CheckKind::Http;
	spec.port = server.port();
	spec.path = "/healthz?token=test-value";
	spec.expected_status = 200;
	spec.timeout = std::chrono::milliseconds(2000);

	NetworkProbe probe(spec);
	EXPECT_TRUE(probe.probe().has_value());

	spec.expected_status = 204;
	NetworkProbe mismatched(spec);
	const auto result = mismatched.probe();
	ASSERT_FALSE(result.has_value());
	EXPECT_NE(result.error().find("unexpected status"), std::string::npos);
	EXPECT_FALSE(result.error().contains("test-value"));
}

TEST(HealthCheckerTest, HttpProbeChecksBodyPattern)
{
	LocalServer server(http_response(200, "OK", "status: ready"));

	HealthCheckSpec spec;
	spec.kind = CheckKind::Http;
	spec.port = server.port();
	spec.timeout = std::chrono::milliseconds(2000);

	spec.expected_body = "ready";
	NetworkProbe matching(spec);
	EXPECT_TRUE(matching.probe().has_value());

	spec.expected_body = "degraded";
	NetworkProbe mismatched(spec);
	EXPECT_FALSE(mismatched.probe().has_value());
}

TEST(HealthCheckerTest, NetworkProbeRequiresAValidPort)
{
	for (const auto port : { -1, 0, 65536, 127675 })
	{
		HealthCheckSpec spec;
		spec.kind = CheckKind::Tcp;
		spec.port = port;

		NetworkProbe probe(spec);
		const auto result = probe.probe();

		ASSERT_FALSE(result.has_value());
		EXPECT_NE(result.error().find(std::format("got {}", port)), std::string::npos) << result.error();
	}
}
