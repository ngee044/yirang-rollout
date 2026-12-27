#include <gtest/gtest.h>

#include "TemporaryDirectory.h"
#include "Logger.h"

#include "Configurations.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace YirangAgent;
using namespace Utilities;

namespace
{
	class ArgumentFixture
	{
	public:
		explicit ArgumentFixture(std::vector<std::string> values) : values_(std::move(values))
		{
			pointers_.reserve(values_.size() + 1);
			pointers_.push_back(program_.data());

			for (auto& value : values_)
			{
				pointers_.push_back(value.data());
			}
		}

		auto parser(void) -> ArgumentParser { return ArgumentParser(static_cast<int32_t>(pointers_.size()), pointers_.data()); }

	private:
		std::string program_{ "yirang-agent-test" };
		std::vector<std::string> values_;
		std::vector<char*> pointers_;
	};

	class TemporaryConfig
	{
	public:
		explicit TemporaryConfig(const std::string& contents)
		{
			path_ = directory_.path("configuration.json");
			std::ofstream stream(path_, std::ios::binary);
			stream << contents;
		}

		ArgumentFixture arguments(void) const { return ArgumentFixture({ "--config_path", path_ }); }

		auto path(void) const -> std::string { return path_; }

	private:
		TestSupport::TemporaryDirectory directory_;
		std::string path_;
	};

	auto absent_config_path(void) -> std::string { return (std::filesystem::temp_directory_path() / "yirang-agent-absent.json").string(); }
}

TEST(ConfigurationsTest, MissingFileFallsBackToDefaults)
{
	const auto path = absent_config_path();
	std::error_code error;
	std::filesystem::remove(path, error);

	ArgumentFixture arguments({ "--config_path", path });
	const Configurations configurations(arguments.parser());

	EXPECT_EQ(configurations.main_title(), "yirang-agent");
	EXPECT_EQ(configurations.poll_wait_seconds(), 20);
	EXPECT_EQ(configurations.keep_previous_releases(), 2);
	EXPECT_EQ(configurations.s3_region(), "us-east-1");
	EXPECT_TRUE(configurations.queue_url().empty());
	EXPECT_TRUE(configurations.s3_bucket().empty());
}

TEST(ConfigurationsTest, UnavailableFileIsNamedInTheFailureWithoutCreatingItsFolder)
{
	const TestSupport::TemporaryDirectory tree;
	const auto absent = tree.path("typo/agent.json");
	const auto unreadable = tree.write("agent.json", R"({"device_id":"pc-001","queue_url":"q","s3_bucket":"b","version_root":"/data/versions"})");
	std::filesystem::permissions(unreadable, std::filesystem::perms::none);

	const auto folder = tree.path("folder.json");
	std::filesystem::create_directory(folder);

	std::vector<std::string> paths{ absent, folder };
	if (!std::ifstream(unreadable).is_open())
	{
		paths.push_back(unreadable);
	}
	for (const auto& path : paths)
	{
		ArgumentFixture arguments({ "--config_path", path });
		const Configurations configurations(arguments.parser());
		const auto required = configurations.validate_required();
		ASSERT_FALSE(required.has_value());
		EXPECT_TRUE(required.error().starts_with("device_id is required (")) << required.error();
		EXPECT_TRUE(required.error().contains(path)) << required.error();
	}
	EXPECT_FALSE(std::filesystem::exists(tree.path("typo"))) << "잘못 적은 경로에 폴더를 만들었다";

	ArgumentFixture arguments({ "--config_path", absent, "--device_id", "pc-001", "--queue_url", "q", "--s3_bucket", "b", "--version_root", tree.path("versions") });
	EXPECT_TRUE(Configurations(arguments.parser()).validate_required().has_value()) << "인자만으로 완성한 설정은 계속 허용해야 한다";
}

TEST(ConfigurationsTest, MalformedJsonKeepsDefaults)
{
	{
		const TemporaryConfig config("{ this is not valid json");
		auto arguments = config.arguments();
		const Configurations configurations(arguments.parser());

		EXPECT_EQ(configurations.main_title(), "yirang-agent");
		EXPECT_EQ(configurations.poll_wait_seconds(), 20);
	}

	{
		const TemporaryConfig config(R"([1, 2, 3])");
		auto arguments = config.arguments();
		const Configurations configurations(arguments.parser());

		EXPECT_EQ(configurations.main_title(), "yirang-agent");
		EXPECT_EQ(configurations.keep_previous_releases(), 2);
	}
}

TEST(ConfigurationsTest, OutOfRangeValuesAreClamped)
{
	const TemporaryConfig config(R"({
		"write_file_log": 99,
		"write_console_log": -3,
		"write_interval": 70000,
		"poll_wait_seconds": 60,
		"keep_previous_releases": -1,
		"s3_region": ""
	})");

	auto arguments = config.arguments();
	const Configurations configurations(arguments.parser());

	EXPECT_EQ(configurations.write_file_log(), LogTypes::Information);
	EXPECT_EQ(configurations.write_console_log(), LogTypes::Information);
	EXPECT_EQ(configurations.write_interval(), 1000);
	EXPECT_EQ(configurations.poll_wait_seconds(), 20);
	EXPECT_EQ(configurations.keep_previous_releases(), 2);
	EXPECT_EQ(configurations.s3_region(), "us-east-1");
}

TEST(ConfigurationsTest, CommandLineArgumentsOverrideFileValues)
{
	const TemporaryConfig config(R"({
		"main_title": "from-file",
		"device_id": "from-file",
		"queue_url": "https://sqs.example/from-file",
		"s3_bucket": "bucket-from-file",
		"write_console_log": 2
	})");

	ArgumentFixture arguments({ "--config_path", config.path(), "--main_title", "from-cli", "--device_id", "pc-001", "--queue_url", "https://sqs.example/from-cli",
								"--s3_bucket", "bucket-from-cli", "--write_console_log", "5" });
	const Configurations configurations(arguments.parser());

	EXPECT_EQ(configurations.main_title(), "from-cli");
	EXPECT_EQ(configurations.device_id(), "pc-001");
	EXPECT_EQ(configurations.queue_url(), "https://sqs.example/from-cli");
	EXPECT_EQ(configurations.s3_bucket(), "bucket-from-cli");
	EXPECT_EQ(configurations.write_console_log(), LogTypes::Debug);
}

TEST(ConfigurationsTest, ValidateRequiredRejectsIncompleteConfiguration)
{
	{
		const TemporaryConfig config(R"({"device_id": "pc-001", "s3_bucket": "yirang-releases"})");
		auto arguments = config.arguments();
		const Configurations configurations(arguments.parser());

		const auto result = configurations.validate_required();
		ASSERT_FALSE(result.has_value());
		EXPECT_NE(result.error().find("queue_url"), std::string::npos);
	}

	{
		const TemporaryConfig config(R"({"device_id": "pc-001", "queue_url": "https://sqs.example/q"})");
		auto arguments = config.arguments();
		const Configurations configurations(arguments.parser());

		const auto result = configurations.validate_required();
		ASSERT_FALSE(result.has_value());
		EXPECT_NE(result.error().find("s3_bucket"), std::string::npos);
	}

	{
		const TemporaryConfig config(R"({"device_id": "pc-001", "queue_url": "https://sqs.example/q", "s3_bucket": "yirang-releases"})");
		auto arguments = config.arguments();
		const Configurations configurations(arguments.parser());

		EXPECT_TRUE(configurations.validate_required().has_value());
	}
}

TEST(ConfigurationsTest, ValidateRequiredRejectsIdenticalRoots)
{
	const TemporaryConfig config(R"({
		"device_id": "pc-001",
		"queue_url": "https://sqs.example/q",
		"s3_bucket": "yirang-releases",
		"version_root": "/tmp/yirang-shared",
		"service_root": "/tmp/yirang-shared"
	})");

	auto arguments = config.arguments();
	const Configurations configurations(arguments.parser());

	const auto result = configurations.validate_required();

	ASSERT_FALSE(result.has_value());
	EXPECT_NE(result.error().find("service_root"), std::string::npos);
}

TEST(ConfigurationsTest, ValidateRequiredRejectsServiceInsideVersionRoot)
{
	ArgumentFixture arguments({ "--config_path", absent_config_path(), "--device_id", "pc-001", "--queue_url", "https://sqs.example/q", "--s3_bucket", "bucket",
								"--version_root", "/tmp/yirang-review-root/", "--service_root", "/tmp/yirang-review-root/service" });
	const Configurations configurations(arguments.parser());
	const auto result = configurations.validate_required();
	ASSERT_FALSE(result.has_value());
	EXPECT_NE(result.error().find("service_root"), std::string::npos);
}

TEST(ConfigurationsTest, ValidateRequiredAllowsSiblingRootsWithSharedNamePrefix)
{
	ArgumentFixture arguments({ "--config_path", absent_config_path(), "--device_id", "pc-001", "--queue_url", "https://sqs.example/q", "--s3_bucket", "bucket",
								"--version_root", "/tmp/yirang-review-root", "--service_root", "/tmp/yirang-review-root-service" });
	const Configurations configurations(arguments.parser());
	EXPECT_TRUE(configurations.validate_required().has_value());
}

TEST(ConfigurationsTest, ValidateRequiredRejectsCacheInsideInstalledReleases)
{
	for (const auto& version_root : { "/tmp/yirang-review-service/releases", "/tmp/yirang-review-service/releases/active" })
	{
		ArgumentFixture arguments({ "--config_path", absent_config_path(), "--device_id", "pc-001", "--queue_url", "https://sqs.example/q", "--s3_bucket", "bucket",
									"--version_root", version_root, "--service_root", "/tmp/yirang-review-service" });
		const Configurations configurations(arguments.parser());
		EXPECT_FALSE(configurations.validate_required().has_value());
	}
}

TEST(ConfigurationsTest, ValidateRequiredAllowsCacheAlongsideInstalledReleases)
{
	ArgumentFixture arguments({ "--config_path", absent_config_path(), "--device_id", "pc-001", "--queue_url", "https://sqs.example/q", "--s3_bucket", "bucket",
								"--version_root", "/tmp/yirang-review-service/cache", "--service_root", "/tmp/yirang-review-service" });
	const Configurations configurations(arguments.parser());
	EXPECT_TRUE(configurations.validate_required().has_value());
}

TEST(ConfigurationsTest, PathsAndTitleAreNormalised)
{
	{
		const TemporaryConfig config(R"({"log_root_path": "/tmp/yirang-logs", "main_title": "agent/main\\worker"})");
		auto arguments = config.arguments();
		const Configurations configurations(arguments.parser());

		EXPECT_EQ(configurations.log_root_path(), "/tmp/yirang-logs/");
		EXPECT_EQ(configurations.main_title(), "agent_main_worker");
	}

	{
		const TemporaryConfig config(R"({"log_root_path": ""})");
		auto arguments = config.arguments();
		const Configurations configurations(arguments.parser());

		EXPECT_EQ(configurations.log_root_path(), configurations.root_path());

		EXPECT_EQ(configurations.version_root(), (std::filesystem::path(configurations.root_path()) / "versions").string());
	}
}

TEST(ConfigurationsTest, NestedServiceAndHealthSectionsAreLoaded)
{
	TemporaryConfig config(R"({
		"queue_url": "https://sqs.example/q",
		"s3_bucket": "b",
		"version_root": "/tmp/yr-v",
		"service_root": "/tmp/yr-s",
		"service": {
			"executable": "bin/app",
			"arguments": ["--flag", "value"],
			"working_directory": "/tmp/wd",
			"stop_timeout_seconds": 7,
			"startup_timeout_seconds": 11, "watchdog_enabled": true
		},
		"health": {
			"kind": "http",
			"host": "10.0.0.1",
			"port": 9090,
			"path": "/ready",
			"expected_status": 204,
			"timeout_ms": 1234,
			"interval_ms": 200,
			"success_threshold": 2,
			"failure_threshold": 5
		}
	})");

	auto arguments = config.arguments();
	const Configurations configurations(arguments.parser());

	EXPECT_EQ(configurations.service_executable(), "bin/app");
	ASSERT_EQ(configurations.service_arguments().size(), 2u);
	EXPECT_EQ(configurations.service_arguments().at(0), "--flag");
	EXPECT_EQ(configurations.service_working_directory(), "/tmp/wd");
	EXPECT_EQ(configurations.stop_timeout_seconds(), 7);
	EXPECT_EQ(configurations.startup_timeout_seconds(), 11);
	EXPECT_TRUE(configurations.watchdog_enabled());

	EXPECT_EQ(configurations.health_kind(), "http");
	EXPECT_EQ(configurations.health_host(), "10.0.0.1");
	EXPECT_EQ(configurations.health_port(), 9090);
	EXPECT_EQ(configurations.health_path(), "/ready");
	EXPECT_EQ(configurations.health_expected_status(), 204);
	EXPECT_EQ(configurations.health_timeout_ms(), 1234);
	EXPECT_EQ(configurations.health_interval_ms(), 200);
	EXPECT_EQ(configurations.health_success_threshold(), 2);
	EXPECT_EQ(configurations.health_failure_threshold(), 5);
}

TEST(ConfigurationsTest, InsecureTlsDefaultsToFalseAndIsOptIn)
{
	{
		ArgumentFixture arguments({ "--config_path", absent_config_path() });
		const Configurations configurations(arguments.parser());

		EXPECT_FALSE(configurations.allow_insecure_tls());
	}

	{
		const TemporaryConfig config(R"({"allow_insecure_tls": true})");
		auto arguments = config.arguments();
		const Configurations configurations(arguments.parser());

		EXPECT_TRUE(configurations.allow_insecure_tls());
	}

	{
		const TemporaryConfig config(R"({"allow_insecure_tls": "true"})");
		auto arguments = config.arguments();
		const Configurations configurations(arguments.parser());

		EXPECT_FALSE(configurations.allow_insecure_tls());
	}

	{
		const TemporaryConfig config(R"({"allow_insecure_tls": true})");
		ArgumentFixture arguments({ "--config_path", config.path(), "--allow_insecure_tls", "false" });
		const Configurations configurations(arguments.parser());

		EXPECT_FALSE(configurations.allow_insecure_tls());
	}
}

TEST(ConfigurationsTest, QueueEndpointFallsBackToTheStoreEndpoint)
{
	{
		const TemporaryConfig config(R"({"s3_endpoint": "http://storage.internal:8333", "s3_region": "ap-northeast-2"})");
		auto arguments = config.arguments();
		const Configurations configurations(arguments.parser());

		EXPECT_EQ(configurations.queue_endpoint(), "http://storage.internal:8333");
		EXPECT_EQ(configurations.queue_region(), "ap-northeast-2");
	}

	{
		ArgumentFixture arguments({ "--config_path", absent_config_path() });
		const Configurations configurations(arguments.parser());

		EXPECT_EQ(configurations.queue_endpoint(), "");
		EXPECT_EQ(configurations.queue_region(), "us-east-1");
	}
}

TEST(ConfigurationsTest, QueueEndpointFallsBackToTheOverriddenStoreEndpoint)
{
	const TemporaryConfig config(R"({"s3_endpoint": "http://from-file:8333"})");
	ArgumentFixture arguments({ "--config_path", config.path(), "--s3_endpoint", "http://from-argument:8333", "--s3_region", "eu-central-1" });
	const Configurations configurations(arguments.parser());

	EXPECT_EQ(configurations.queue_endpoint(), "http://from-argument:8333");
	EXPECT_EQ(configurations.queue_region(), "eu-central-1");
}

TEST(ConfigurationsTest, QueueEndpointIsIndependentOfTheStoreEndpoint)
{
	const TemporaryConfig config(R"({
		"s3_endpoint": "http://storage.internal:8333",
		"s3_region": "ap-northeast-2",
		"queue_endpoint": "http://queue.internal:9324",
		"queue_region": "us-west-2"
	})");
	auto arguments = config.arguments();
	const Configurations configurations(arguments.parser());

	EXPECT_EQ(configurations.s3_endpoint(), "http://storage.internal:8333");
	EXPECT_EQ(configurations.s3_region(), "ap-northeast-2");
	EXPECT_EQ(configurations.queue_endpoint(), "http://queue.internal:9324");
	EXPECT_EQ(configurations.queue_region(), "us-west-2");
}

TEST(ConfigurationsTest, QueueEndpointAcceptsAnArgumentOverride)
{
	const TemporaryConfig config(R"({"s3_endpoint": "http://storage.internal:8333", "queue_endpoint": "http://queue.internal:9324"})");
	ArgumentFixture arguments({ "--config_path", config.path(), "--queue_endpoint", "http://other.internal:9325", "--queue_region", "eu-west-1" });
	const Configurations configurations(arguments.parser());

	EXPECT_EQ(configurations.queue_endpoint(), "http://other.internal:9325");
	EXPECT_EQ(configurations.queue_region(), "eu-west-1");
	EXPECT_EQ(configurations.s3_endpoint(), "http://storage.internal:8333");
}

TEST(ConfigurationsTest, ValidateRequiredRejectsAMissingDeviceId)
{
	const TemporaryConfig config(R"({"queue_url": "https://sqs.example/q", "s3_bucket": "yirang-releases"})");
	auto arguments = config.arguments();
	const Configurations configurations(arguments.parser());

	const auto result = configurations.validate_required();

	ASSERT_FALSE(result.has_value());
	EXPECT_NE(result.error().find("device_id"), std::string::npos) << result.error();
}

TEST(ConfigurationsTest, ValidateRequiredRejectsAResultQueueThatIsTheCommandQueue)
{
	const TemporaryConfig config(R"({
		"device_id": "pc-001",
		"queue_url": "https://sqs.example/q",
		"result_queue_url": "https://sqs.example/q",
		"s3_bucket": "yirang-releases"
	})");

	auto arguments = config.arguments();
	const Configurations configurations(arguments.parser());

	const auto result = configurations.validate_required();

	ASSERT_FALSE(result.has_value());
	EXPECT_NE(result.error().find("result_queue_url"), std::string::npos) << result.error();
}

TEST(ConfigurationsTest, RejectsServiceReachedThroughACacheLink)
{
	const TemporaryConfig config("{}");
	const auto root = std::filesystem::path(config.path() + ".paths");
	const auto versions = root / "versions";
	const auto service = root / "service";
	std::filesystem::create_directories(versions);
	std::filesystem::create_directories(service);
	if (!TestSupport::create_test_link(service, versions / "live"))
	{
		GTEST_SKIP() << "this filesystem or account cannot create symbolic links";
	}
	ArgumentFixture arguments({ "--config_path", config.path(), "--device_id", "pc-001", "--queue_url", "https://sqs.example/q", "--s3_bucket", "bucket",
								"--version_root", versions.string(), "--service_root", (versions / "live").string() });
	const Configurations configurations(arguments.parser());
	EXPECT_FALSE(configurations.validate_required().has_value());
	std::filesystem::remove_all(root);
}

TEST(ConfigurationsTest, RejectsFilesystemRootAsCacheEvenWithoutAService)
{
	ArgumentFixture arguments({ "--config_path", absent_config_path(), "--device_id", "pc-001", "--queue_url", "https://sqs.example/q", "--s3_bucket", "bucket",
								"--version_root", std::filesystem::current_path().root_path().string() });
	const Configurations configurations(arguments.parser());
	EXPECT_FALSE(configurations.validate_required().has_value());
}

TEST(ConfigurationsTest, WatchdogRequiresExplicitOptIn)
{
	TemporaryConfig config("{}");
	Configurations options(config.arguments().parser());
	EXPECT_FALSE(options.watchdog_enabled());
}

TEST(ConfigurationsTest, VisibilityTimeoutDefaultsAndBounds)
{
	for (const auto value : { 0, 8, 300, 43200, 43201 })
	{
		TemporaryConfig config("{\"visibility_timeout_seconds\":" + std::to_string(value) + "}");
		Configurations options(config.arguments().parser());
		EXPECT_EQ(options.visibility_timeout_seconds(), (value > 0 && value <= 43200) ? value : 300);
	}
}

TEST(LoggingTest, RetentionUsesFileClockAndOnlyMatchingApplicationLogs)
{
	TestSupport::TemporaryDirectory tree;
	tree.write("test_2001-01-01.log", "recent");
	const auto expired = tree.write("test_2002-02-02.log", "old");
	const auto other = tree.write("other_2002-02-02.log", "foreign");
	const auto unrelated = tree.write("test_notes.log", "notes");
	for (const auto& name : { expired, other, unrelated })
	{
		std::filesystem::last_write_time(name, std::filesystem::file_time_type::clock::now() - std::chrono::days(10));
	}
	auto& logger = Utilities::Logger::handle();
	auto original = logger.log_root();
	auto console = logger.console_mode();
	logger.log_root(tree.path() + "/");
	logger.console_mode(Utilities::LogTypes::None);
	logger.start("test");
	logger.stop();
	logger.log_root(original);
	logger.console_mode(console);
	EXPECT_EQ(tree.read("test_2001-01-01.log"), "recent");
	EXPECT_FALSE(std::filesystem::exists(expired));
	EXPECT_EQ(tree.read("other_2002-02-02.log"), "foreign");
	EXPECT_EQ(tree.read("test_notes.log"), "notes");
}

TEST(LoggingTest, UnavailableLogDirectoryIsReportedOnceWithoutTerminatingTheProcess)
{
	TestSupport::TemporaryDirectory tree;
	tree.write("blocked", "not a directory");
	auto& logger = Utilities::Logger::handle();
	const auto original = logger.log_root();
	const auto console = logger.console_mode();
	const auto file = logger.file_mode();
	logger.console_mode(Utilities::LogTypes::Information);
	const auto record = [&](const std::string& folder, Utilities::LogTypes file_level = Utilities::LogTypes::Information)
	{
		logger.log_root(folder);
		logger.file_mode(file_level);
		testing::internal::CaptureStdout();
		testing::internal::CaptureStderr();
		logger.start("test");
		logger.write(Utilities::LogTypes::Information, "message");
		logger.stop();
		testing::internal::GetCapturedStdout();
		return testing::internal::GetCapturedStderr();
	};
	const auto missing_folder = record(tree.path("blocked") + "/logs/");
	const auto recovered = record(tree.path("logs") + "/");
	const std::filesystem::directory_iterator created(tree.path("logs"));
	const auto log_file = created == std::filesystem::directory_iterator{} ? std::filesystem::path(tree.path("logs/none")) : created->path();
	std::filesystem::remove(log_file);
	std::filesystem::create_directory(log_file);
	const auto unwritable_file = record(tree.path("logs") + "/");
	std::filesystem::remove(log_file);
	const auto recovered_again = record(tree.path("logs") + "/");
	const auto console_only_message = record(tree.path("blocked") + "/logs/", Utilities::LogTypes::Error);
	logger.log_root(original);
	logger.console_mode(console);
	logger.file_mode(file);

	for (const auto& notice : { missing_folder, unwritable_file, console_only_message })
	{
		EXPECT_TRUE(notice.starts_with("cannot write log file: ")) << notice;
		EXPECT_EQ(std::count(notice.begin(), notice.end(), '\n'), 1);
	}
	EXPECT_EQ(recovered, "");
	EXPECT_EQ(recovered_again, "");
	EXPECT_EQ(log_file.extension(), ".log");
	EXPECT_EQ(tree.read("blocked"), "not a directory");
}

TEST(ConfigurationsTest, RejectsTruncatedOrMistypedConfigurationBeforeStorageAccess)
{
	for (const auto* invalid :
		 { R"("version_root":"cache\u0000/partial")", R"("service":{"executable":"bin/app\u0000-other"})", R"("service":{"arguments":["a",null]})",
		   R"("health":{"kind":false})", R"("group":null)", R"("poll_wait_seconds":4294967296)", R"("service":[])", R"("allow_insecure_tls":"false")" })
	{
		const TemporaryConfig config(std::string(R"({"device_id":"one","queue_url":"q","s3_bucket":"b",)") + invalid + "}");
		auto arguments = config.arguments();
		const Configurations settings(arguments.parser());
		EXPECT_FALSE(settings.validate_required().has_value()) << invalid;
	}
}

TEST(ConfigurationsTest, ServiceUsesItsConfigurationDirectoryForRelativeDataAndLogPaths)
{
	const TemporaryConfig config(
		R"({"device_id":"one","queue_url":"q","s3_bucket":"b","version_root":"data/versions","service_root":"data/service","log_root_path":"data/logs/"})");
	auto arguments = config.arguments();
	Configurations settings(arguments.parser());
	settings.resolve_service_paths();
	ASSERT_TRUE(settings.validate_required().has_value());
	const auto data = std::filesystem::path(config.path()).parent_path() / "data";
	EXPECT_EQ(std::filesystem::path(settings.version_root()), data / "versions");
	EXPECT_EQ(std::filesystem::path(settings.service_root()), data / "service");
	EXPECT_EQ(std::filesystem::path(settings.log_root_path()).parent_path(), data / "logs");
}
