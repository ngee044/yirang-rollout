#include <gtest/gtest.h>

#include "TemporaryDirectory.h"
#include "AgentStorage.h"

#include "AgentMessage.h"
#include "AgentService.h"
#include "JsonFile.h"
#include "ReleasePath.h"
#include "IDownloadSource.h"
#include "NativeProcess.h"
#include "IMessagePublisher.h"

#include "ISystemControl.h"

#include <boost/json.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>
#include <sstream>
#include <string>

using namespace YirangAgent;

namespace
{
	class TemporaryTree : public TestSupport::TemporaryDirectory
	{
	public:
		auto make_version(const std::string& release_id) -> std::string
		{
			const auto directory = root() / "versions" / release_id;

			std::error_code error;
			std::filesystem::create_directories(directory, error);

			std::ofstream stream(directory / "app.exe", std::ios::binary);
			stream << "payload";

			return directory.string();
		}

		auto version_root(void) const -> std::string { return (root() / "versions").string(); }
		auto service_root(void) const -> std::string { return (root() / "service").string(); }

		auto make_sibling(const std::string& name) -> std::string
		{
			const auto directory = root() / name;

			std::error_code error;
			std::filesystem::create_directories(directory, error);

			std::ofstream stream(directory / "secret.txt", std::ios::binary);
			stream << "secret";

			return directory.string();
		}
	};

	auto make_service(const TemporaryTree& tree) -> AgentService
	{
		AgentOptions options;
		options.device_id = "pc-001";
		options.group = "kiosk";
		options.version_root = tree.version_root();
		options.service_root = tree.service_root();

		return AgentService(options, nullptr);
	}

	class RecordingPublisher : public Messaging::IMessagePublisher
	{
	public:
		auto send(const std::string& queue_url, const std::string& body) -> std::expected<void, std::string> override
		{
			queue_url_ = queue_url;
			body_ = body;
			++count_;

			return {};
		}

		auto queue_url(void) const -> std::string { return queue_url_; }
		auto body(void) const -> std::string { return body_; }
		auto count(void) const -> int { return count_; }

	private:
		std::string queue_url_;
		std::string body_;
		int count_{ 0 };
	};

	class RecordingSystemControl : public Process::ISystemControl
	{
	public:
		auto request_reboot(void) -> std::expected<void, std::string> override
		{
			++count_;

			if (!failure_.empty())
			{
				return std::unexpected(failure_);
			}

			return {};
		}

		auto fail_with(const std::string& reason) -> void { failure_ = reason; }
		auto count(void) const -> int { return count_; }

	private:
		int count_{ 0 };
		std::string failure_;
	};

	class FailingStore : public Artifact::IDownloadSource
	{
	public:
		auto download(const std::string&, const std::string&, const std::string&) -> std::expected<void, Artifact::DownloadError> override
		{
			++attempts;
			return std::unexpected(Artifact::DownloadError{ "download refused", false });
		}
		int attempts{ 0 };
	};

	class MissingObjectStore : public Artifact::IDownloadSource
	{
	public:
		auto download(const std::string& key, const std::string&, const std::string&) -> std::expected<void, Artifact::DownloadError> override
		{
			return std::unexpected(Artifact::DownloadError{ std::format("artifact '{}' does not exist in the store", key), true });
		}
	};

	class ContentStore : public Artifact::IDownloadSource
	{
	public:
		explicit ContentStore(std::string content, int failures = 0) : content_(std::move(content)), failures_(failures) {}
		auto download(const std::string&, const std::string&, const std::string& local_path) -> std::expected<void, Artifact::DownloadError> override
		{
			if (attempts++ < failures_)
			{
				return std::unexpected(Artifact::DownloadError{ "temporarily unavailable", false });
			}
			std::error_code error;
			std::filesystem::create_directories(std::filesystem::path(local_path).parent_path(), error);
			std::ofstream stream(local_path, std::ios::binary);
			stream << content_;
			return {};
		}
		int attempts{ 0 };

	private:
		std::string content_;
		int failures_;
	};

	auto envelope(const std::string& command, const std::string& payload = "{}") -> std::string
	{
		return R"({"command":")" + command + R"(","payload":)" + payload + "}";
	}

	auto group_envelope(const std::string& command, const std::string& target_group) -> std::string
	{
		return R"({"command":")" + command + R"(","payload":{},"target_group":")" + target_group + R"("})";
	}
}

TEST(AgentServiceTest, RegistersEverySupportedCommand)
{
	TemporaryTree tree;
	auto service = make_service(tree);

	const auto names = service.commands();

	EXPECT_EQ(names.size(), 8u);
	for (const auto* expected : { Commands::kDownloadVersion, Commands::kApplyVersion, Commands::kCurrentStatus, Commands::kCleanOldVersion, Commands::kRollbackVersion,
								  Commands::kUpdateConfiguration, Commands::kRestartService, Commands::kRebootDevice })
	{
		EXPECT_NE(std::find(names.begin(), names.end(), std::string(expected)), names.end()) << expected;
	}
}

TEST(AgentServiceTest, UnknownCommandIsConsumedAndReportedAsFailure)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher);

	EXPECT_TRUE(service.handle(envelope("no_such_command")).has_value());
	EXPECT_NE(publisher->body().find("no_such_command"), std::string::npos);
	EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos);
}

TEST(AgentServiceTest, MalformedEnvelopeIsConsumedAndReported)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher);

	EXPECT_TRUE(service.handle("{ not json").has_value());
	EXPECT_TRUE(service.handle(R"([1,2,3])").has_value());
	EXPECT_TRUE(service.handle(R"({"payload":{}})").has_value());
	EXPECT_TRUE(service.handle(R"({"command":"","payload":{}})").has_value());

	EXPECT_EQ(publisher->count(), 4);
	EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos);
}

TEST(AgentServiceTest, CleanOldVersionRemovesEveryDownloadedVersion)
{
	TemporaryTree tree;
	tree.make_version("rel_1");
	tree.make_version("rel_2");
	auto service = make_service(tree);

	ASSERT_TRUE(std::filesystem::exists(tree.version_root() + "/rel_1"));

	const auto result = service.handle(envelope(Commands::kCleanOldVersion));

	ASSERT_TRUE(result.has_value()) << (result.has_value() ? "" : result.error());
	EXPECT_FALSE(std::filesystem::exists(tree.version_root() + "/rel_1"));
	EXPECT_FALSE(std::filesystem::exists(tree.version_root() + "/rel_2"));
	EXPECT_TRUE(std::filesystem::exists(tree.version_root()));
}

TEST(AgentServiceTest, CleanOldVersionRefusesAndConsumesWhenRootsAreIdentical)
{
	TemporaryTree tree;
	tree.make_version("rel_1");
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.service_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher);

	const auto result = service.handle(envelope(Commands::kCleanOldVersion));

	ASSERT_TRUE(result.has_value());
	EXPECT_EQ(publisher->count(), 1);
	EXPECT_NE(publisher->body().find("service_root"), std::string::npos) << publisher->body();
	EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos);
	EXPECT_TRUE(std::filesystem::exists(tree.version_root() + "/rel_1"));
}

TEST(AgentServiceTest, CleanOldVersionPreservesNestedServiceAndState)
{
	TemporaryTree tree;
	const auto release = tree.make_version("service/releases/active");
	const auto state_path = std::filesystem::path(tree.version_root()) / "service/state.json";
	std::ofstream(state_path) << R"({"active":"active"})";
	auto publisher = std::make_shared<RecordingPublisher>();
	AgentOptions options;
	options.version_root = tree.version_root() + "/";
	options.service_root = tree.version_root() + "/service";
	options.result_queue_url = "https://sqs.example/results";
	AgentService service(options, nullptr, publisher);

	EXPECT_TRUE(service.handle(envelope(Commands::kCleanOldVersion)).has_value());
	EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos);
	EXPECT_TRUE(std::filesystem::exists(state_path));
	EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(release) / "app.exe"));
}

TEST(AgentServiceTest, CleanOldVersionRejectsServiceSymlinkInsideCache)
{
	TemporaryTree tree;
	const auto release = tree.make_version("rel_1");
	if (!TestSupport::create_test_link(tree.version_root(), tree.service_root()))
	{
		GTEST_SKIP() << "this filesystem or account cannot create symbolic links";
	}
	auto publisher = std::make_shared<RecordingPublisher>();
	AgentOptions options;
	options.version_root = tree.version_root();
	options.service_root = tree.service_root() + "/rel_1";
	options.result_queue_url = "https://sqs.example/results";
	AgentService service(options, nullptr, publisher);

	EXPECT_TRUE(service.handle(envelope(Commands::kCleanOldVersion)).has_value());
	EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos);
	EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(release) / "app.exe"));
}

TEST(AgentServiceTest, CleanOldVersionPreservesReleasesAliasedIntoCache)
{
	TemporaryTree tree;
	const auto release = tree.make_version("active");
	std::filesystem::create_directories(tree.service_root());
	if (!TestSupport::create_test_link(tree.version_root(), std::filesystem::path(tree.service_root()) / "releases"))
	{
		GTEST_SKIP() << "this filesystem or account cannot create symbolic links";
	}
	auto publisher = std::make_shared<RecordingPublisher>();
	AgentOptions options;
	options.version_root = tree.version_root();
	options.service_root = tree.service_root();
	options.result_queue_url = "https://sqs.example/results";
	AgentService service(options, nullptr, publisher);

	EXPECT_TRUE(service.handle(envelope(Commands::kCleanOldVersion)).has_value());
	EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos);
	EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(release) / "app.exe"));
}

TEST(AgentServiceTest, CurrentStatusReportsDiskAndVersions)
{
	TemporaryTree tree;
	tree.make_version("rel_1");
	auto service = make_service(tree);

	const auto result = service.handle(envelope(Commands::kCurrentStatus));

	ASSERT_TRUE(result.has_value()) << (result.has_value() ? "" : result.error());

	const auto report = service.last_report();
	EXPECT_NE(report.find("disk_available_bytes"), std::string::npos);
	EXPECT_NE(report.find("pc-001"), std::string::npos);
	EXPECT_NE(report.find("rel_1"), std::string::npos);
}

TEST(AgentServiceTest, ApplyAndRollbackAreConsumedWhenTheEngineIsNotConfigured)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher);

	EXPECT_TRUE(service.handle(envelope(Commands::kRollbackVersion, R"({"release_id":"rel_absent"})")).has_value());
	EXPECT_NE(publisher->body().find("deployment engine is not configured"), std::string::npos) << publisher->body();

	EXPECT_TRUE(service.handle(envelope(Commands::kApplyVersion, R"({"release_id":"rel_absent"})")).has_value());
	EXPECT_NE(publisher->body().find("deployment engine is not configured"), std::string::npos) << publisher->body();
	EXPECT_EQ(publisher->count(), 2);
	EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos);
}

TEST(AgentServiceTest, UpdateConfigurationMergesValuesIntoTheActiveRelease)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();

	const auto staging = std::filesystem::path(tree.make_version("rel_1"));

	std::error_code error;
	std::filesystem::create_directories(staging / "config", error);
	{
		std::ofstream stream(staging / "config" / "app.json", std::ios::binary);
		stream << R"({"endpoint":"https://old","retries":1,"nested":{"a":1,"b":2}})";
	}

	Install::InstallOptions install_options;
	install_options.service_root = tree.service_root();

	auto installer = std::make_shared<Install::ReleaseInstaller>(install_options);
	ASSERT_TRUE(installer->install("rel_1", staging.string()).has_value());
	ASSERT_TRUE(installer->activate("rel_1").has_value());

	Deploy::ServiceSpec spec;
	spec.executable = "app.exe";

	auto engine = std::make_shared<Deploy::DeploymentEngine>(installer, std::make_shared<Process::NativeProcessSupervisor>(), spec, Health::HealthCheckSpec{});

	AgentOptions options;
	options.version_root = tree.version_root();
	options.service_root = tree.service_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher, engine);

	const auto existing = tree.write("service/releases/rel_1/config/app.json.tmp", "in use");
	const auto shared
		= std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::group_read | std::filesystem::perms::others_read;
	std::filesystem::permissions(tree.path("service/releases/rel_1/config/app.json"), shared);
	const auto payload = R"({"path":"config/app.json","values":{"endpoint":"https://new","nested":{"b":9}}})";
	EXPECT_TRUE(service.handle(envelope(Commands::kUpdateConfiguration, payload)).has_value());
	EXPECT_NE(publisher->body().find("\"success\":true"), std::string::npos) << publisher->body();

	std::ifstream stream(std::filesystem::path(installer->release_directory("rel_1")) / "config" / "app.json", std::ios::binary);
	std::ostringstream buffer;
	buffer << stream.rdbuf();

	const auto document = boost::json::parse(buffer.str()).as_object();
#ifndef _WIN32
	EXPECT_EQ(std::filesystem::status(tree.path("service/releases/rel_1/config/app.json")).permissions(), shared) << "다른 계정이 설정 파일을 읽지 못하게 됐다";
#endif
	EXPECT_TRUE(std::filesystem::exists(existing));
	EXPECT_EQ(tree.read("service/releases/rel_1/config/app.json.tmp"), "in use");
	EXPECT_EQ(document.at("endpoint").as_string(), "https://new");
	EXPECT_EQ(document.at("retries").as_int64(), 1) << "병합이 건드리지 않은 키를 잃었다";
	EXPECT_EQ(document.at("nested").as_object().at("a").as_int64(), 1) << "중첩 객체가 통째로 교체됐다";
	EXPECT_EQ(document.at("nested").as_object().at("b").as_int64(), 9);
}

TEST(AgentServiceTest, UpdateConfigurationNeverChangesANumberItCannotRepresent)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();
	const auto staging = tree.make_version("rel_1");
	tree.write("versions/rel_1/app.json", R"({"scale":96130712789.59317,"limit":18446744073709551615,"note":"\" 99999999999999999999","mode":"a"})");
	tree.write("versions/rel_1/wide.json", R"({"serial":99999999999999999999,"mode":"a"})");

	Install::InstallOptions install_options;
	install_options.service_root = tree.service_root();
	auto installer = std::make_shared<Install::ReleaseInstaller>(install_options);
	ASSERT_TRUE(installer->install("rel_1", staging).has_value());
	ASSERT_TRUE(installer->activate("rel_1").has_value());
	Deploy::ServiceSpec spec;
	spec.executable = "app.exe";
	auto engine = std::make_shared<Deploy::DeploymentEngine>(installer, std::make_shared<Process::NativeProcessSupervisor>(), spec, Health::HealthCheckSpec{});
	AgentOptions options;
	options.version_root = tree.version_root();
	options.service_root = tree.service_root();
	options.result_queue_url = "https://sqs.example/results";
	AgentService service(options, nullptr, publisher, engine);
	const auto update = [&](const std::string& payload)
	{
		EXPECT_TRUE(service.handle(envelope(Commands::kUpdateConfiguration, payload)).has_value());
		return publisher->body();
	};

	auto report = update(R"({"path":"app.json","values":{"mode":"b","ratio":447361765582.00235}})");
	EXPECT_NE(report.find(R"("success":true)"), std::string::npos) << report;
	const auto updated = Storage::read_json_object(tree.path("service/releases/rel_1/app.json"));
	ASSERT_TRUE(updated.has_value()) << updated.error().message;
	EXPECT_EQ(updated->at("scale").as_double(), 96130712789.59317);
	EXPECT_EQ(updated->at("ratio").as_double(), 447361765582.00235);
	EXPECT_EQ(updated->at("limit").as_uint64(), 18446744073709551615u);

	for (const auto* payload : { R"({"path":"wide.json","values":{"mode":"b"}})", R"({"path":"app.json","values":{"serial":-9223372036854775809}})" })
	{
		report = update(payload);
		EXPECT_NE(report.find(R"("success":false)"), std::string::npos) << report;
		EXPECT_NE(report.find("does not fit in 64 bits"), std::string::npos) << report;
	}
	EXPECT_EQ(tree.read("service/releases/rel_1/wide.json"), R"({"serial":99999999999999999999,"mode":"a"})");
}

TEST(AgentServiceTest, UpdateConfigurationRejectsAPathThatEscapesTheRelease)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();

	const auto staging = std::filesystem::path(tree.make_version("rel_1"));

	Install::InstallOptions install_options;
	install_options.service_root = tree.service_root();

	auto installer = std::make_shared<Install::ReleaseInstaller>(install_options);
	ASSERT_TRUE(installer->install("rel_1", staging.string()).has_value());
	ASSERT_TRUE(installer->activate("rel_1").has_value());

	Deploy::ServiceSpec spec;
	spec.executable = "app.exe";

	auto engine = std::make_shared<Deploy::DeploymentEngine>(installer, std::make_shared<Process::NativeProcessSupervisor>(), spec, Health::HealthCheckSpec{});

	AgentOptions options;
	options.version_root = tree.version_root();
	options.service_root = tree.service_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher, engine);

	EXPECT_TRUE(service.handle(envelope(Commands::kUpdateConfiguration, R"({"path":"../../escape.json","values":{"a":1}})")).has_value());
	EXPECT_NE(publisher->body().find("inside the release"), std::string::npos) << publisher->body();
	EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos);
}

TEST(AgentServiceTest, RestartAndRebootAreConsumedWhenTheirDependenciesAreMissing)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher);

	EXPECT_TRUE(service.handle(envelope(Commands::kRestartService, "{}")).has_value());
	EXPECT_NE(publisher->body().find("deployment engine is not configured"), std::string::npos) << publisher->body();

	EXPECT_TRUE(service.handle(envelope(Commands::kRebootDevice, "{}")).has_value());
	EXPECT_NE(publisher->body().find("rebooting is not available"), std::string::npos) << publisher->body();
}

TEST(AgentServiceTest, RebootDeviceReportsBeforeTheDeviceGoesDown)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();
	auto system = std::make_shared<RecordingSystemControl>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher, nullptr, system);

	EXPECT_TRUE(service.handle(envelope(Commands::kRebootDevice, "{}")).has_value());

	EXPECT_EQ(system->count(), 1);
	EXPECT_EQ(publisher->count(), 1) << "재부팅 전에 결과를 보고하지 않았다";
	EXPECT_NE(publisher->body().find("\"success\":true"), std::string::npos) << publisher->body();
	EXPECT_NE(publisher->body().find("reboot scheduled"), std::string::npos) << publisher->body();
}

TEST(AgentServiceTest, RebootDeviceIsConsumedWhenTheSystemRefuses)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();
	auto system = std::make_shared<RecordingSystemControl>();
	system->fail_with("rebooting requires root privileges");

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher, nullptr, system);

	EXPECT_TRUE(service.handle(envelope(Commands::kRebootDevice, "{}")).has_value());
	EXPECT_NE(publisher->body().find("requires root privileges"), std::string::npos) << publisher->body();
	EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos);
}

TEST(AgentServiceTest, ApplyRejectsAVersionThatWasNotDownloaded)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();

	Install::InstallOptions install_options;
	install_options.service_root = tree.service_root();

	Deploy::ServiceSpec spec;
	spec.executable = "app.exe";

	auto engine = std::make_shared<Deploy::DeploymentEngine>(std::make_shared<Install::ReleaseInstaller>(install_options),
															 std::make_shared<Process::NativeProcessSupervisor>(), spec, Health::HealthCheckSpec{});

	AgentOptions options;
	options.version_root = tree.version_root();
	options.service_root = tree.service_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher, engine);

	EXPECT_TRUE(service.handle(envelope(Commands::kApplyVersion, R"({"release_id":"rel_absent"})")).has_value());
	EXPECT_NE(publisher->body().find("not downloaded"), std::string::npos) << publisher->body();
	EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(tree.service_root()) / "state.json"));
}

TEST(AgentServiceTest, DownloadVersionRejectsAndConsumesEmptyArtifacts)
{
	TemporaryTree tree;
	auto store = std::make_shared<FailingStore>();
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, store, publisher);

	const auto result = service.handle(envelope(Commands::kDownloadVersion, R"({"release_id":"rel_1","artifacts":[]})"));

	ASSERT_TRUE(result.has_value());
	EXPECT_EQ(publisher->count(), 1);
	EXPECT_NE(publisher->body().find("must not be empty"), std::string::npos) << publisher->body();
	EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(tree.version_root()) / "rel_1"));
}

TEST(AgentServiceTest, FailedDownloadLeavesNoVersionDirectory)
{
	TemporaryTree tree;
	auto store = std::make_shared<FailingStore>();
	AgentOptions options;
	options.version_root = tree.version_root();

	AgentService service(options, store, nullptr);

	const auto result = service.handle(envelope(
		Commands::kDownloadVersion, R"({"release_id":"rel_2","artifacts":[{"install_path":"app.exe","download_url":"https://s3.example/test","sha256":"deadbeef"}]})"));

	ASSERT_FALSE(result.has_value());
	EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(tree.version_root()) / "rel_2"));
}

TEST(AgentServiceTest, UsesReplyQueueWhenNoResultQueueIsConfigured)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "";

	AgentService service(options, nullptr, publisher);

	AgentMessage message;
	message.command = Commands::kCurrentStatus;
	message.payload = "{}";
	message.reply_queue_url = "https://sqs.example/from-envelope";

	ASSERT_TRUE(service.handle(serialize_agent_message(message)).has_value());
	EXPECT_EQ(publisher->queue_url(), "https://sqs.example/from-envelope");
}

TEST(AgentServiceTest, DownloadVersionConsumesWhenTheArtifactStoreIsMissing)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher);

	const auto result = service.handle(envelope(Commands::kDownloadVersion, R"({"release_id":"rel_1","artifacts":[]})"));

	ASSERT_TRUE(result.has_value());
	EXPECT_NE(publisher->body().find("artifact store"), std::string::npos) << publisher->body();
}

TEST(AgentServiceTest, DownloadVersionKeepsTheVersionRootWhenReleaseIdIsAPathReference)
{
	TemporaryTree tree;
	tree.make_version("keep_me");
	const auto sibling = tree.make_sibling("neighbour");

	auto store = std::make_shared<FailingStore>();
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, store, publisher);

	const auto result = service.handle(envelope(
		Commands::kDownloadVersion, R"({"release_id":".","artifacts":[{"install_path":"app.exe","download_url":"https://s3.example/test","sha256":"deadbeef"}]})"));

	ASSERT_TRUE(result.has_value());
	EXPECT_NE(publisher->body().find("path reference"), std::string::npos) << publisher->body();
	EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(tree.version_root()) / "keep_me" / "app.exe"));
	EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(sibling) / "secret.txt"));
}

TEST(AgentServiceTest, DownloadVersionKeepsSiblingsWhenReleaseIdEscapesTheVersionRoot)
{
	TemporaryTree tree;
	tree.make_version("keep_me");
	const auto sibling = tree.make_sibling("neighbour");

	auto store = std::make_shared<FailingStore>();
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, store, publisher);

	const auto result = service.handle(
		envelope(Commands::kDownloadVersion,
				 R"({"release_id":"../neighbour","artifacts":[{"install_path":"app.exe","download_url":"https://s3.example/test","sha256":"deadbeef"}]})"));

	ASSERT_TRUE(result.has_value());
	EXPECT_NE(publisher->body().find("path separator"), std::string::npos) << publisher->body();
	EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(sibling) / "secret.txt"));
	EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(tree.version_root()) / "keep_me" / "app.exe"));
}

TEST(AgentServiceTest, DownloadVersionRejectsEveryReleaseIdThatIsNotASingleName)
{
	for (const auto* release_id : { "", ".", "..", "../neighbour", "a/b", "a\\\\b" })
	{
		TemporaryTree tree;
		tree.make_version("keep_me");
		const auto sibling = tree.make_sibling("neighbour");

		auto store = std::make_shared<FailingStore>();
		AgentOptions options;
		options.version_root = tree.version_root();

		AgentService service(options, store, nullptr);

		const std::string payload = std::string(R"({"release_id":")") + release_id
									+ R"(","artifacts":[{"install_path":"app.exe","download_url":"https://s3.example/test","sha256":"deadbeef"}]})";

		const auto result = service.handle(envelope(Commands::kDownloadVersion, payload));

		EXPECT_TRUE(result.has_value()) << release_id;
		EXPECT_TRUE(std::filesystem::exists(tree.version_root())) << release_id;
		EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(tree.version_root()) / "keep_me" / "app.exe")) << release_id;
		EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(sibling) / "secret.txt")) << release_id;
	}
}

TEST(AgentServiceTest, ApplyAndRollbackRejectAPathReferenceBeforeReachingTheEngine)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();

	Install::InstallOptions install_options;
	install_options.service_root = tree.service_root();

	Deploy::ServiceSpec spec;
	spec.executable = "app.exe";

	auto engine = std::make_shared<Deploy::DeploymentEngine>(std::make_shared<Install::ReleaseInstaller>(install_options),
															 std::make_shared<Process::NativeProcessSupervisor>(), spec, Health::HealthCheckSpec{});

	AgentOptions options;
	options.version_root = tree.version_root();
	options.service_root = tree.service_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher, engine);

	EXPECT_TRUE(service.handle(envelope(Commands::kApplyVersion, R"({"release_id":".."})")).has_value());
	EXPECT_NE(publisher->body().find("path reference"), std::string::npos) << publisher->body();

	EXPECT_TRUE(service.handle(envelope(Commands::kRollbackVersion, R"({"release_id":".."})")).has_value());
	EXPECT_NE(publisher->body().find("path reference"), std::string::npos) << publisher->body();

	EXPECT_EQ(publisher->count(), 2);
	EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(tree.service_root()) / "state.json"));
}

TEST(AgentServiceTest, MissingReleaseIdIsConsumedAndReported)
{
	TemporaryTree tree;
	auto store = std::make_shared<FailingStore>();
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, store, publisher);

	const auto result = service.handle(
		envelope(Commands::kDownloadVersion, R"({"artifacts":[{"install_path":"app.exe","download_url":"https://s3.example/test","sha256":"deadbeef"}]})"));

	ASSERT_TRUE(result.has_value());
	EXPECT_EQ(publisher->count(), 1);
	EXPECT_NE(publisher->body().find("release_id"), std::string::npos) << publisher->body();
	EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos);
}

TEST(AgentServiceTest, InstallPathEscapeIsConsumedAndReported)
{
	TemporaryTree tree;
	auto store = std::make_shared<FailingStore>();
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, store, publisher);

	const auto result = service.handle(
		envelope(Commands::kDownloadVersion,
				 R"({"release_id":"rel_1","artifacts":[{"install_path":"../escape.exe","download_url":"https://s3.example/test","sha256":"deadbeef"}]})"));

	ASSERT_TRUE(result.has_value());
	EXPECT_NE(publisher->body().find("install_path"), std::string::npos) << publisher->body();
	EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(tree.version_root()) / "rel_1"));
}

TEST(AgentServiceTest, Sha256MismatchIsConsumedAndReported)
{
	TemporaryTree tree;
	auto store = std::make_shared<ContentStore>("payload");
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, store, publisher);

	const auto result = service.handle(envelope(
		Commands::kDownloadVersion, R"({"release_id":"rel_1","artifacts":[{"install_path":"app.exe","download_url":"https://s3.example/test","sha256":"deadbeef"}]})"));

	ASSERT_TRUE(result.has_value());
	EXPECT_EQ(publisher->count(), 1);
	EXPECT_NE(publisher->body().find("sha256 mismatch"), std::string::npos) << publisher->body();
	EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(tree.version_root()) / "rel_1"));
}

TEST(AgentServiceTest, AbsentObjectIsConsumedWhenTheStoreConfirmsAbsence)
{
	TemporaryTree tree;
	auto store = std::make_shared<MissingObjectStore>();
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, store, publisher);

	const auto result = service.handle(envelope(
		Commands::kDownloadVersion, R"({"release_id":"rel_1","artifacts":[{"install_path":"app.exe","download_url":"https://s3.example/test","sha256":"deadbeef"}]})"));

	ASSERT_TRUE(result.has_value());
	EXPECT_EQ(publisher->count(), 1);
	EXPECT_NE(publisher->body().find("does not exist in the store"), std::string::npos) << publisher->body();
}

TEST(AgentServiceTest, TransientFailureIsRetriedUntilTheAttemptLimit)
{
	TemporaryTree tree;
	auto store = std::make_shared<FailingStore>();
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, store, publisher);

	const auto raw = envelope(Commands::kDownloadVersion,
							  R"({"release_id":"rel_2","artifacts":[{"install_path":"app.exe","download_url":"https://s3.example/test","sha256":"deadbeef"}]})");

	for (uint32_t attempt = 1; attempt < kMaxTransientAttempts; ++attempt)
	{
		EXPECT_FALSE(service.handle(raw).has_value()) << attempt;
	}

	EXPECT_TRUE(service.handle(raw).has_value());
	EXPECT_EQ(publisher->count(), static_cast<int>(kMaxTransientAttempts));
	EXPECT_EQ(store->attempts, static_cast<int>(kMaxTransientAttempts) * 3);
}

TEST(AgentServiceTest, AnotherMessageResetsTheAttemptCounter)
{
	TemporaryTree tree;
	auto store = std::make_shared<FailingStore>();

	AgentOptions options;
	options.version_root = tree.version_root();

	AgentService service(options, store, nullptr);

	const auto first = envelope(Commands::kDownloadVersion,
								R"({"release_id":"rel_a","artifacts":[{"install_path":"app.exe","download_url":"https://s3.example/test","sha256":"deadbeef"}]})");
	const auto second = envelope(Commands::kDownloadVersion,
								 R"({"release_id":"rel_b","artifacts":[{"install_path":"app.exe","download_url":"https://s3.example/test","sha256":"deadbeef"}]})");

	for (uint32_t attempt = 1; attempt < kMaxTransientAttempts; ++attempt)
	{
		EXPECT_FALSE(service.handle(first).has_value()) << attempt;
	}

	EXPECT_FALSE(service.handle(second).has_value());
	EXPECT_FALSE(service.handle(first).has_value());
}

TEST(AgentServiceTest, PermanentFailureClearsTheAttemptCounter)
{
	TemporaryTree tree;
	auto store = std::make_shared<FailingStore>();

	AgentOptions options;
	options.version_root = tree.version_root();

	AgentService service(options, store, nullptr);

	const auto broken = envelope(Commands::kDownloadVersion, R"({"release_id":"rel_1","artifacts":[]})");
	const auto transient = envelope(Commands::kDownloadVersion,
									R"({"release_id":"rel_1","artifacts":[{"install_path":"app.exe","download_url":"https://s3.example/test","sha256":"deadbeef"}]})");

	for (uint32_t attempt = 1; attempt < kMaxTransientAttempts; ++attempt)
	{
		EXPECT_FALSE(service.handle(transient).has_value()) << attempt;
	}

	EXPECT_TRUE(service.handle(broken).has_value());
	EXPECT_FALSE(service.handle(transient).has_value());
}

TEST(AgentMessageTest, SerializeParseRoundTrip)
{
	AgentMessage message;
	message.command = Commands::kDownloadVersion;
	message.payload = R"({"release_id":"rel_1"})";
	message.reply_queue_url = "https://sqs.example/result";

	const auto restored = parse_agent_message(serialize_agent_message(message));

	ASSERT_TRUE(restored.has_value()) << (restored.has_value() ? "" : restored.error());
	EXPECT_EQ(restored.value().command, message.command);
	EXPECT_EQ(restored.value().reply_queue_url, message.reply_queue_url);
	EXPECT_NE(restored.value().payload.find("rel_1"), std::string::npos);
}

TEST(AgentMessageTest, MissingPayloadBecomesEmptyObject)
{
	const auto parsed = parse_agent_message(R"({"command":"current_status"})");

	ASSERT_TRUE(parsed.has_value());
	EXPECT_EQ(parsed.value().payload, "{}");
}

TEST(AgentServiceTest, ReportsOutcomeToResultQueue)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.device_id = "pc-001";
	options.group = "kiosk";
	options.version_root = tree.version_root();
	options.service_root = tree.service_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher);

	ASSERT_TRUE(service.handle(envelope(Commands::kCurrentStatus)).has_value());

	EXPECT_EQ(publisher->count(), 1);
	EXPECT_EQ(publisher->queue_url(), "https://sqs.example/results");
	EXPECT_NE(publisher->body().find("\"success\":true"), std::string::npos);
	EXPECT_NE(publisher->body().find("current_status"), std::string::npos);
	EXPECT_NE(publisher->body().find("pc-001"), std::string::npos);
}

TEST(AgentServiceTest, SkipsReportWhenResultQueueIsNotConfigured)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.version_root = tree.version_root();

	AgentService service(options, nullptr, publisher);

	ASSERT_TRUE(service.handle(envelope(Commands::kCurrentStatus)).has_value());

	EXPECT_EQ(publisher->count(), 0);
}

TEST(AgentServiceTest, CommandForAnotherGroupIsRefusedAndConsumed)
{
	TemporaryTree tree;
	tree.make_version("rel_1");
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.device_id = "pc-001";
	options.group = "kiosk";
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher);

	const auto result = service.handle(group_envelope(Commands::kCleanOldVersion, "warehouse"));

	ASSERT_TRUE(result.has_value());
	EXPECT_EQ(publisher->count(), 1);
	EXPECT_NE(publisher->body().find("targets group 'warehouse'"), std::string::npos) << publisher->body();
	EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos);
	EXPECT_TRUE(std::filesystem::exists(tree.version_root() + "/rel_1")) << "다른 그룹 명령이 실행되었다";
}

TEST(AgentServiceTest, CommandForTheOwnGroupRuns)
{
	TemporaryTree tree;
	tree.make_version("rel_1");
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.device_id = "pc-001";
	options.group = "kiosk";
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher);

	ASSERT_TRUE(service.handle(group_envelope(Commands::kCleanOldVersion, "kiosk")).has_value());

	EXPECT_NE(publisher->body().find("\"success\":true"), std::string::npos) << publisher->body();
	EXPECT_FALSE(std::filesystem::exists(tree.version_root() + "/rel_1"));
}

TEST(AgentServiceTest, AnEnvelopeWithoutATargetGroupRunsOnEveryDevice)
{
	TemporaryTree tree;
	tree.make_version("rel_1");

	AgentOptions options;
	options.device_id = "pc-001";
	options.group = "kiosk";
	options.version_root = tree.version_root();

	AgentService service(options, nullptr, nullptr);

	ASSERT_TRUE(service.handle(envelope(Commands::kCleanOldVersion)).has_value());
	EXPECT_FALSE(std::filesystem::exists(tree.version_root() + "/rel_1"));
}

TEST(AgentMessageTest, TargetGroupSurvivesTheRoundTrip)
{
	AgentMessage message;
	message.command = Commands::kApplyVersion;
	message.payload = R"({"release_id":"rel_1"})";
	message.target_group = "kiosk";

	const auto restored = parse_agent_message(serialize_agent_message(message));

	ASSERT_TRUE(restored.has_value()) << (restored.has_value() ? "" : restored.error());
	EXPECT_EQ(restored.value().target_group, "kiosk");

	message.target_group.clear();
	EXPECT_EQ(serialize_agent_message(message).find("target_group"), std::string::npos);
}

TEST(AgentServiceTest, ADeviceWithoutAGroupRefusesAGroupTargetedCommand)
{
	TemporaryTree tree;
	tree.make_version("rel_1");
	auto publisher = std::make_shared<RecordingPublisher>();

	AgentOptions options;
	options.device_id = "pc-001";
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";

	AgentService service(options, nullptr, publisher);

	const auto result = service.handle(group_envelope(Commands::kCleanOldVersion, "kiosk"));

	ASSERT_TRUE(result.has_value());
	EXPECT_EQ(publisher->count(), 1);
	EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos) << publisher->body();
	EXPECT_TRUE(std::filesystem::exists(tree.version_root() + "/rel_1"));
}

TEST(AgentServiceTest, CleanPreservesServiceReachedThroughAnOutwardCacheLink)
{
	TemporaryTree tree;
	tree.make_version("v1");
	std::filesystem::create_directories(tree.service_root());
	const auto entry = std::filesystem::path(tree.version_root()) / "live";
	if (!TestSupport::create_test_link(tree.service_root(), entry))
	{
		GTEST_SKIP() << "this filesystem or account cannot create symbolic links";
	}
	const auto alias = std::filesystem::path(tree.service_root()).parent_path() / "alias";
	if (!TestSupport::create_test_link(entry, alias))
	{
		GTEST_SKIP() << "this filesystem or account cannot create symbolic links";
	}
	const auto state = entry / "state.json";
	std::ofstream(state) << R"({"active":"v1"})";

	for (const auto& path : { entry, alias })
	{
		auto publisher = std::make_shared<RecordingPublisher>();
		AgentOptions options;
		options.version_root = tree.version_root();
		options.service_root = path.string();
		options.result_queue_url = "https://sqs.example/results";
		AgentService service(options, nullptr, publisher);
		ASSERT_TRUE(service.handle(envelope(Commands::kCleanOldVersion)).has_value());
		EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos);
		EXPECT_TRUE(std::filesystem::is_symlink(entry));
		EXPECT_TRUE(std::filesystem::is_regular_file(state));
		EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(tree.version_root()) / "v1"));
	}
}

TEST(AgentMessageTest, SharedCommandAndPathContract)
{
	const auto contract = Storage::read_json_object(YIRANG_CONTRACT_PATH);
	ASSERT_TRUE(contract.has_value());
	const auto names = boost::json::value_to<std::vector<std::string>>(contract->at("commands"));
	const auto destructive = boost::json::value_to<std::vector<std::string>>(contract->at("confirmation"));
	EXPECT_TRUE(std::ranges::equal(names, Commands::kAll));
	EXPECT_TRUE(std::ranges::equal(destructive, Commands::kDestructive));
	const TemporaryTree tree;
	EXPECT_TRUE(std::ranges::is_permutation(names, make_service(tree).commands()));
	for (const auto& pair : boost::json::value_to<std::vector<std::string>>(contract->at("conflict_pairs")))
	{
		const auto boundary = pair.find('|');
		ASSERT_NE(boundary, std::string::npos);
		std::set<std::string> paths;
		ASSERT_TRUE(Storage::claim_install_path(paths, pair.substr(0, boundary)).has_value());
		EXPECT_FALSE(Storage::claim_install_path(paths, pair.substr(boundary + 1)).has_value()) << pair;
	}
	for (bool valid : { true, false })
	{
		for (const auto& id : boost::json::value_to<std::vector<std::string>>(contract->at(valid ? "valid_ids" : "invalid_ids")))
		{
			EXPECT_EQ(Storage::validate_release_id(id).has_value(), valid) << id;
		}
		for (const auto& path : boost::json::value_to<std::vector<std::string>>(contract->at(valid ? "valid_paths" : "invalid_paths")))
		{
			EXPECT_EQ(Storage::validate_relative_path(path, "install_path").has_value(), valid) << path;
		}
		for (const auto& integer : boost::json::value_to<std::vector<std::string>>(contract->at(valid ? "valid_integers" : "invalid_integers")))
		{
			EXPECT_EQ(Storage::parse_json_object(std::format("{{\"value\":{}}}", integer)).has_value(), valid) << integer;
		}
	}
}

TEST(AgentMessageTest, RejectsInvalidCommandAndRoutingFieldsButIgnoresExtensions)
{
	for (const auto* invalid : { "{}", R"({"command":""})", R"({"command":1})", R"({"command":"reboot_device\u0000extra"})",
								 R"({"command":"current_status","target_group":123})", R"({"command":"current_status","reply_queue_url":true})" })
	{
		EXPECT_FALSE(parse_agent_message(invalid).has_value());
	}
	EXPECT_TRUE(parse_agent_message(R"({"command":"current_status","future":1})").has_value());
}

TEST(AgentServiceTest, ReplayedRequestAfterRestartDoesNotScheduleAnotherReboot)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();
	auto system = std::make_shared<RecordingSystemControl>();
	AgentOptions options;
	options.service_root = tree.service_root();
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";
	const auto command = envelope(Commands::kRebootDevice, R"({"request_id":"r_1"})");

	{
		AgentService first(options, nullptr, publisher, nullptr, system);
		ASSERT_TRUE(first.handle(command).has_value());
		ASSERT_TRUE(first.handle(command).has_value());
	}
	AgentService resumed(options, nullptr, publisher, nullptr, system);
	ASSERT_TRUE(resumed.handle(command).has_value());
	EXPECT_EQ(system->count(), 1);
	EXPECT_EQ(publisher->count(), 3);
	EXPECT_NE(publisher->body().find("\"request_id\":\"r_1\""), std::string::npos);
	EXPECT_NE(publisher->body().find("\"success\":true"), std::string::npos);
	ASSERT_TRUE(resumed.handle(envelope(Commands::kRebootDevice, R"({"request_id":"r_2"})")).has_value());
	EXPECT_EQ(system->count(), 2);
}

TEST(AgentServiceTest, OldCleanRequestCannotEraseANewerDownload)
{
	TemporaryTree tree;
	tree.make_version("old");
	auto service = make_service(tree);
	const auto clean = envelope(Commands::kCleanOldVersion, R"({"request_id":"clean-1"})");
	ASSERT_TRUE(service.handle(clean).has_value());
	ASSERT_FALSE(std::filesystem::exists(std::filesystem::path(tree.version_root()) / "old"));
	const auto fresh = tree.make_version("fresh");
	auto resumed = make_service(tree);
	ASSERT_TRUE(resumed.handle(clean).has_value());
	EXPECT_TRUE(std::filesystem::is_directory(fresh));
}

TEST(AgentServiceTest, RejectsReusedOrInvalidRequestIdsWithoutSideEffects)
{
	TemporaryTree tree;
	tree.make_version("old");
	auto publisher = std::make_shared<RecordingPublisher>();
	auto system = std::make_shared<RecordingSystemControl>();
	AgentOptions options;
	options.service_root = tree.service_root();
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";
	AgentService service(options, nullptr, publisher, nullptr, system);
	ASSERT_TRUE(service.handle(envelope(Commands::kCleanOldVersion, R"({"request_id":"first"})")).has_value());
	for (const auto* payload : { R"({"request_id":"first"})", R"({"request_id":"../invalid"})", R"({"request_id":42})", "[]" })
	{
		ASSERT_TRUE(service.handle(envelope(Commands::kRebootDevice, payload)).has_value());
		EXPECT_NE(publisher->body().find("\"success\":false"), std::string::npos);
	}
	EXPECT_EQ(system->count(), 0);
}

TEST(AgentServiceTest, UnwritableHistoryPreventsUntrackedDestructiveCommand)
{
	TemporaryTree tree;
	auto system = std::make_shared<RecordingSystemControl>();
	AgentOptions options;
	options.service_root = tree.service_root();
	std::filesystem::create_directories(std::filesystem::path(tree.service_root()) / "commands.json.tmp");
	AgentService service(options, nullptr, nullptr, nullptr, system);
	EXPECT_FALSE(service.handle(envelope(Commands::kRebootDevice, R"({"request_id":"first"})")).has_value());
	EXPECT_EQ(system->count(), 0);
}

TEST(AgentServiceTest, FailedDownloadDoesNotReplaceACompleteCache)
{
	TemporaryTree tree;
	const auto previous = tree.make_version("v1");
	const auto publisher = std::make_shared<RecordingPublisher>();
	AgentOptions options;
	options.version_root = tree.version_root();
	options.service_root = tree.service_root();
	options.result_queue_url = "https://sqs.example/results";
	AgentService service(options, std::make_shared<ContentStore>("corrupt"), publisher);
	ASSERT_TRUE(service
					.handle(envelope(Commands::kDownloadVersion,
									 R"({"release_id":"v1","artifacts":[{"install_path":"app.exe","download_url":"https://s3.example/test","sha256":"wrong"}]})"))
					.has_value());
	EXPECT_NE(publisher->body().find("sha256 mismatch"), std::string::npos);
	std::string original;
	std::ifstream(std::filesystem::path(previous) / "app.exe") >> original;
	EXPECT_EQ(original, "payload");
	EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(tree.version_root()) / ".staging-v1"));
}

TEST(AgentServiceTest, MissingSignedUrlFailsBeforeDownload)
{
	TemporaryTree tree;
	auto store = std::make_shared<FailingStore>();
	auto publisher = std::make_shared<RecordingPublisher>();
	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";
	AgentService service(options, store, publisher);
	ASSERT_TRUE(service.handle(envelope(Commands::kDownloadVersion, R"({"release_id":"rel_1","artifacts":[{"install_path":"app","sha256":"bad"}]})")).has_value());
	EXPECT_TRUE(publisher->body().contains("download_url"));
	EXPECT_EQ(store->attempts, 0);
}

TEST(AgentServiceTest, RetriesTransientTransferAndPublishesVerifiedBytes)
{
	TemporaryTree tree;
	auto store = std::make_shared<ContentStore>("abc", 2);
	AgentOptions options;
	options.version_root = tree.version_root();
	AgentService service(options, store, nullptr);
	ASSERT_TRUE(
		service
			.handle(envelope(
				Commands::kDownloadVersion,
				R"({"release_id":"v1","artifacts":[{"install_path":"bin/app","download_url":"https://s3.example/test","sha256":"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"}]})"))
			.has_value());
	EXPECT_EQ(store->attempts, 3);
	EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(options.version_root) / "v1" / "bin" / "app"));
}

TEST(AgentStorageTest, RecoversOnlyInterruptedWritesBeforeConsumption)
{
	TemporaryTree tree;
	for (const auto* name : { "state.json", "runtime.json", "commands.json" })
	{
		tree.write(std::string("service/") + name, "complete");
		tree.write(std::string("service/") + name + ".tmp", "partial");
	}
	tree.write("service/other.tmp", "owned by service");
	tree.write("versions/.staging-v1/app", "partial");
	tree.write("versions/.retired-v1/app", "good");
	tree.write("versions/.retired-v2/app", "old");
	tree.write("versions/v2/app", "latest");
	AgentStorage storage;
	auto ready = storage.prepare(tree.version_root(), tree.service_root());
	ASSERT_TRUE(ready.has_value()) << ready.error();
	EXPECT_EQ(tree.read("versions/v1/app"), "good");
	EXPECT_EQ(tree.read("versions/v2/app"), "latest");
	EXPECT_FALSE(std::filesystem::exists(tree.path("versions/.retired-v2")));
	EXPECT_FALSE(std::filesystem::exists(tree.path("versions/.staging-v1")));
	EXPECT_EQ(tree.read("service/other.tmp"), "owned by service");
	for (const auto* name : { "state.json", "runtime.json", "commands.json" })
	{
		EXPECT_EQ(tree.read(std::string("service/") + name), "complete");
		EXPECT_FALSE(std::filesystem::exists(tree.path(std::string("service/") + name + ".tmp")));
	}
}

TEST(AgentStorageTest, RefusesConcurrentAgentsEvenAfterCleaningAndReleasesLocksOnExit)
{
	TemporaryTree tree;
	{
		AgentStorage first;
		ASSERT_TRUE(first.prepare(tree.version_root(), tree.service_root()).has_value());
		tree.make_version("v1");
		auto service = make_service(tree);
		ASSERT_TRUE(service.handle(envelope(Commands::kCleanOldVersion)).has_value());
		EXPECT_FALSE(std::filesystem::exists(tree.path("versions/v1")));
		AgentStorage competing_cache;
		EXPECT_FALSE(competing_cache.prepare(tree.version_root(), tree.path("other-service")).has_value());
		AgentStorage competing_service;
		EXPECT_FALSE(competing_service.prepare(tree.path("other-cache"), tree.service_root()).has_value());
	}
	AgentStorage restarted;
	EXPECT_TRUE(restarted.prepare(tree.version_root(), tree.service_root()).has_value());
}

TEST(AgentStorageTest, RefusesUnexpectedTemporaryDirectoryWithoutRemovingIt)
{
	TemporaryTree tree;
	tree.write("service/state.json.tmp/data", "keep");
	AgentStorage storage;
	EXPECT_FALSE(storage.prepare(tree.version_root(), tree.service_root()).has_value());
	EXPECT_EQ(tree.read("service/state.json.tmp/data"), "keep");
}

TEST(AgentStorageTest, UndeletableLeftoversDoNotBlockStartupOrTheNextDownload)
{
	if (!TestSupport::deletion_is_enforced())
	{
		GTEST_SKIP() << "directory permissions are not enforced";
	}
	TemporaryTree tree;
	tree.make_version("v1");
	for (const auto* name : { ".retired-v1", ".staging-v1", ".staging-discard-1" })
	{
		std::filesystem::permissions(tree.make_version(name), std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
	}
	AgentStorage storage;
	const auto ready = storage.prepare(tree.version_root(), tree.service_root());

	AgentOptions options;
	options.version_root = tree.version_root();
	options.service_root = tree.service_root();
	options.result_queue_url = "https://sqs.example/results";
	auto publisher = std::make_shared<RecordingPublisher>();
	AgentService service(options, std::make_shared<ContentStore>("abc"), publisher);
	const auto handled = service.handle(envelope(
		Commands::kDownloadVersion,
		R"({"release_id":"v1","artifacts":[{"install_path":"app","download_url":"https://s3.example/app","sha256":"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"}]})"));
	for (const auto& entry : std::filesystem::directory_iterator(tree.version_root()))
	{
		if (Storage::is_internal_name(entry.path().filename().string()))
		{
			std::filesystem::permissions(entry.path(), std::filesystem::perms::owner_all);
		}
	}

	EXPECT_TRUE(ready.has_value()) << (ready.has_value() ? "" : ready.error());
	EXPECT_TRUE(handled.has_value());
	EXPECT_NE(publisher->body().find(R"("success":true)"), std::string::npos) << publisher->body();
	EXPECT_EQ(tree.read("versions/v1/app"), "abc");
	EXPECT_FALSE(std::filesystem::exists(tree.path("versions/v1/app.exe")));
}

TEST(AgentServiceTest, ResultMessagesCannotRunACommandOrRedirectReports)
{
	TemporaryTree tree;
	auto publisher = std::make_shared<RecordingPublisher>();
	auto system = std::make_shared<RecordingSystemControl>();
	AgentOptions options;
	options.device_id = "pc-1";
	options.version_root = tree.version_root();
	options.queue_url = "https://sqs.example/account/device";
	options.result_queue_url = "https://sqs.example/account/results";
	AgentService service(options, nullptr, publisher, nullptr, system);
	ASSERT_TRUE(service.handle(R"({"device_id":"pc-1","command":"reboot_device","success":true,"detail":"done"})").has_value());
	EXPECT_EQ(system->count(), 0);
	ASSERT_TRUE(service.handle(R"({"command":"current_status","reply_queue_url":"https://sqs.example/account/device"})").has_value());
	EXPECT_EQ(publisher->queue_url(), options.result_queue_url);
	ASSERT_TRUE(service.handle(R"({"command":"current_status","reply_queue_url":"https://sqs.example/account/elsewhere"})").has_value());
	EXPECT_EQ(publisher->queue_url(), options.result_queue_url);
	const auto sent = publisher->count();
	options.result_queue_url.clear();
	AgentService dynamic(options, nullptr, publisher);
	ASSERT_TRUE(dynamic.handle(R"({"command":"current_status","reply_queue_url":"https://sqs.example/account/device"})").has_value());
	ASSERT_TRUE(dynamic.handle(R"({"command":"current_status","reply_queue_url":"https://sqs.example/other/results"})").has_value());
	EXPECT_EQ(publisher->count(), sent);
	ASSERT_TRUE(dynamic.handle(R"({"command":"current_status","reply_queue_url":"https://sqs.example/account/results"})").has_value());
	EXPECT_EQ(publisher->count(), sent + 1);
}

TEST(AgentServiceTest, InterruptedCleanupCannotDeleteNewArrivalsOnReplay)
{
	if (!TestSupport::deletion_is_enforced())
	{
		GTEST_SKIP() << "directory permissions are not enforced";
	}
	TemporaryTree tree;
	AgentOptions options;
	options.version_root = tree.version_root();
	options.service_root = tree.service_root();
	options.result_queue_url = "https://sqs.example/results";
	auto publisher = std::make_shared<RecordingPublisher>();
	auto locked = tree.make_version("first");
	std::filesystem::permissions(locked, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
	const auto request = envelope(Commands::kCleanOldVersion, R"({"request_id":"clean-1"})");
	AgentService first(options, nullptr, publisher);
	EXPECT_TRUE(first.handle(request).has_value());
	std::filesystem::permissions(locked, std::filesystem::perms::owner_all);
	const auto failure = publisher->body();
	EXPECT_NE(failure.find(R"("success":false)"), std::string::npos);
	auto next = tree.make_version("next");
	AgentService second(options, nullptr, publisher);
	EXPECT_TRUE(second.handle(request).has_value());
	EXPECT_EQ(failure, publisher->body());
	EXPECT_TRUE(std::filesystem::is_directory(next));
	EXPECT_TRUE(second.handle(envelope(Commands::kCleanOldVersion, R"({"request_id":"clean-2"})")).has_value());
	EXPECT_FALSE(std::filesystem::exists(next));
}

TEST(AgentServiceTest, TransientDownloadReservesTheRequestUntilTheSamePayloadSucceeds)
{
	TemporaryTree tree;
	tree.make_version("keep");
	auto store = std::make_shared<ContentStore>("abc", 3);
	AgentOptions options;
	options.version_root = tree.version_root();
	options.service_root = tree.service_root();
	const auto download = envelope(
		Commands::kDownloadVersion,
		R"({"request_id":"retry","release_id":"v1","artifacts":[{"install_path":"bin/app","download_url":"https://s3.example/test","sha256":"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"}]})");
	AgentService first(options, store, nullptr);
	ASSERT_FALSE(first.handle(download).has_value());
	EXPECT_EQ(store->attempts, 3);

	AgentService second(options, store, nullptr);
	ASSERT_TRUE(second.handle(envelope(Commands::kCleanOldVersion, R"({"request_id":"retry"})")).has_value());
	EXPECT_TRUE(std::filesystem::exists(tree.path("versions/keep/app.exe")));
	ASSERT_TRUE(second.handle(download).has_value());
	EXPECT_EQ(tree.read("versions/v1/bin/app"), "abc");
	ASSERT_TRUE(second.handle(download).has_value());
	EXPECT_EQ(store->attempts, 4);
}

TEST(AgentStorageTest, CurrentDirectoryUsesTheSameExternalJournalAsItsAbsolutePath)
{
	const auto cache = std::filesystem::canonical(".");
	auto relative = command_history_path(".", {});
	ASSERT_TRUE(relative.has_value());
	EXPECT_EQ(*relative, cache.parent_path() / ("." + cache.filename().string() + ".commands.json"));
	EXPECT_EQ(relative, command_history_path(cache.string(), {}));
}

TEST(AgentStorageTest, PreservesLegacyJournalInsideCacheWithoutBlockingAReleaseDirectory)
{
	TemporaryTree tree;
	const auto legacy = tree.write("versions/...commands.json", "previous");
	{
		AgentStorage storage;
		auto ready = storage.prepare(tree.version_root(), tree.service_root());
		ASSERT_FALSE(ready.has_value());
		EXPECT_TRUE(ready.error().contains("legacy command history"));
		EXPECT_EQ(tree.read("versions/...commands.json"), "previous");
	}
	std::filesystem::rename(legacy, tree.path(".versions.commands.json"));
	tree.make_version("...commands.json");
	AgentStorage storage;
	EXPECT_TRUE(storage.prepare(tree.version_root(), tree.service_root()).has_value());
}

TEST(AgentServiceTest, AddingServiceRootReplaysCacheCleanupWithoutDeletingNewFiles)
{
	TemporaryTree tree;
	tree.make_version("old");
	AgentOptions options;
	options.version_root = tree.version_root();
	options.result_queue_url = "https://sqs.example/results";
	auto publisher = std::make_shared<RecordingPublisher>();
	const auto clean = envelope(Commands::kCleanOldVersion, R"({"request_id":"clean-1"})");
	AgentService first(options, nullptr, publisher);
	ASSERT_TRUE(first.handle(clean).has_value());
	ASSERT_FALSE(std::filesystem::exists(tree.path("versions/old")));
	const auto result = publisher->body();
	const auto history = tree.read(".versions.commands.json");
	ASSERT_FALSE(history.empty());
	const auto fresh = tree.make_version("fresh");
	options.service_root = tree.service_root();
	AgentService resumed(options, nullptr, publisher);
	ASSERT_TRUE(resumed.handle(clean).has_value());
	EXPECT_EQ(publisher->body(), result);
	EXPECT_TRUE(std::filesystem::exists(fresh));
	ASSERT_TRUE(resumed.handle(envelope(Commands::kCleanOldVersion, R"({"request_id":"clean-1","extra":true})")).has_value());
	EXPECT_TRUE(publisher->body().contains("already used"));
	EXPECT_TRUE(std::filesystem::exists(fresh));
	ASSERT_TRUE(resumed.handle(envelope(Commands::kCleanOldVersion, R"({"request_id":"clean-2"})")).has_value());
	EXPECT_FALSE(std::filesystem::exists(fresh));
	EXPECT_EQ(tree.read(".versions.commands.json"), history);
	EXPECT_TRUE(tree.read("service/commands.json").contains("clean-2"));
}

TEST(AgentServiceTest, InvalidCacheHistoryPreventsUntrackedCleanupAfterEnablingService)
{
	TemporaryTree tree;
	auto fresh = tree.make_version("fresh");
	tree.write(".versions.commands.json", "invalid");
	auto service = make_service(tree);
	EXPECT_FALSE(service.handle(envelope(Commands::kCleanOldVersion, R"({"request_id":"clean-1"})")).has_value());
	EXPECT_TRUE(std::filesystem::exists(fresh));
}

TEST(AgentServiceTest, RetriedDownloadFinishesInServiceHistoryAndTakesPrecedence)
{
	TemporaryTree tree;
	auto store = std::make_shared<ContentStore>("abc", 3);
	AgentOptions options;
	options.version_root = tree.version_root();
	const auto download = envelope(
		Commands::kDownloadVersion,
		R"({"request_id":"retry","release_id":"v1","artifacts":[{"install_path":"app","download_url":"https://s3.example/test","sha256":"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"}]})");
	AgentService first(options, store);
	ASSERT_FALSE(first.handle(download).has_value());
	ASSERT_EQ(store->attempts, 3);
	options.service_root = tree.service_root();
	AgentService resumed(options, store);
	ASSERT_TRUE(resumed.handle(download).has_value());
	ASSERT_EQ(tree.read("versions/v1/app"), "abc");
	ASSERT_TRUE(resumed.handle(download).has_value());
	EXPECT_EQ(store->attempts, 4);
}

TEST(AgentStorageTest, RefusesToBypassLegacyHistoryNextToAnAlias)
{
	TemporaryTree tree;
	tree.make_version("fresh");
	if (!TestSupport::create_test_link(tree.version_root(), tree.path("alias")))
	{
		GTEST_SKIP() << "this filesystem or account cannot create symbolic links";
	}
	tree.write(".alias.commands.json", "{}");
	AgentStorage storage;
	auto ready = storage.prepare(tree.path("alias") + "/", {});
	ASSERT_FALSE(ready.has_value());
	EXPECT_TRUE(ready.error().contains("legacy command history"));
	EXPECT_EQ(tree.read(".alias.commands.json"), "{}");
	EXPECT_EQ(tree.read("versions/fresh/app.exe"), "payload");
}
