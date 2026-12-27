#include <gtest/gtest.h>

#include "LoopbackListener.h"
#include "TemporaryDirectory.h"

#include "DeploymentEngine.h"
#include "ReleaseManifest.h"
#include "NativeProcess.h"
#ifdef _WIN32
#include "WindowsFixture.h"
#endif

#include <boost/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#endif

using namespace Deploy;

namespace
{
	class FakeSupervisor : public Process::IProcessSupervisor
	{
	public:
		auto start(const Process::ProcessStartOptions& options) -> std::expected<Process::ProcessHandle, std::string> override
		{
			started_.push_back(options.executable_path);

			if (fail_start_ || fail_start_number_ == started_.size())
			{
				return std::unexpected("start refused");
			}

			Process::ProcessHandle handle{ ++next_id_, static_cast<uint64_t>(next_id_) + 1000 };
			if (options.before_exec)
			{
				auto recorded = options.before_exec(handle);
				if (!recorded)
				{
					return std::unexpected(recorded.error());
				}
			}
			state_.insert({ handle.id, alive_after_start_ && exit_start_number_ != started_.size() ? Process::ProcessState::Running : Process::ProcessState::Exited });
			token_.insert({ handle.id, handle.start_token });

			return handle;
		}

		auto adopt(const Process::ProcessHandle& handle) -> std::expected<Process::ProcessHandle, std::string> override
		{
			adopted_.push_back(handle.id);
			if (fail_adopt_)
			{
				return std::unexpected("cannot inspect running instance");
			}
			if (descendants_left_)
			{
				return std::unexpected(Process::kRecordedDescendantsLeft);
			}

			auto recorded = token_.find(handle.id);
			if (recorded == token_.end() || recorded->second != handle.start_token)
			{
				return std::unexpected(Process::kRecordedProcessGone);
			}

			auto living = state_.find(handle.id);
			if (living == state_.end() || living->second != Process::ProcessState::Running)
			{
				return std::unexpected(Process::kRecordedProcessGone);
			}

			return handle;
		}

		auto stop(const Process::ProcessHandle& handle, std::chrono::seconds) -> std::expected<void, std::string> override
		{
			stopped_.push_back(handle.id);
			if (on_stop_)
			{
				on_stop_();
			}

			if (fail_stop_)
			{
				return std::unexpected("stop refused");
			}

			state_[handle.id] = Process::ProcessState::Exited;

			return {};
		}

		auto status(const Process::ProcessHandle& handle) -> std::expected<Process::ProcessStatus, std::string> override
		{
			Process::ProcessStatus reported;

			auto iter = state_.find(handle.id);
			reported.state = (iter == state_.end()) ? Process::ProcessState::Unknown : iter->second;

			return reported;
		}

		auto started(void) const -> std::vector<std::string> { return started_; }
		auto stopped(void) const -> std::vector<int64_t> { return stopped_; }
		auto adopted(void) const -> std::vector<int64_t> { return adopted_; }

		auto fail_adopt(void) -> void { fail_adopt_ = true; }
		auto fail_start(void) -> void { fail_start_ = true; }
		auto fail_stop(void) -> void { fail_stop_ = true; }
		auto leave_descendants(void) -> void { descendants_left_ = true; }
		auto on_stop(std::function<void(void)> callback) -> void { on_stop_ = std::move(callback); }

		auto fail_next_start(void) -> void { fail_start_number_ = started_.size() + 1; }
		auto exit_on_next_start(void) -> void { exit_start_number_ = started_.size() + 1; }

		auto terminate_current(void) -> void { state_[next_id_] = Process::ProcessState::Signaled; }
		auto uncertain(void) -> void { state_[next_id_] = Process::ProcessState::Unknown; }
		auto exit_immediately(void) -> void { alive_after_start_ = false; }

		auto already_running(int64_t id, uint64_t token) -> void
		{
			state_[id] = Process::ProcessState::Running;
			token_[id] = token;

			if (id > next_id_)
			{
				next_id_ = id;
			}
		}

	private:
		std::map<int64_t, Process::ProcessState> state_;
		std::map<int64_t, uint64_t> token_;
		std::vector<std::string> started_;
		std::vector<int64_t> stopped_;
		std::vector<int64_t> adopted_;

		int64_t next_id_{ 0 };
		bool fail_adopt_{ false };
		size_t fail_start_number_{ 0 };
		size_t exit_start_number_{ 0 };
		bool fail_start_{ false };
		bool fail_stop_{ false };
		bool descendants_left_{ false };
		bool alive_after_start_{ true };
		std::function<void(void)> on_stop_;
	};

	class TemporaryTree : public TestSupport::TemporaryDirectory
	{
	public:
		TemporaryTree(void) { std::filesystem::create_directories(root() / "service"); }
		auto service_root(void) const -> std::string { return (root() / "service").string(); }

		auto stage(const std::string& release_id, const std::string& executable = "app.exe") const -> std::string
		{
			const auto directory = root() / "cache" / release_id;
			std::filesystem::create_directories(directory);

			std::ofstream stream(directory / executable, std::ios::binary);
			stream << "binary " << release_id;
			stream.close();

			return directory.string();
		}
	};

	auto record_path(const TemporaryTree& tree) -> std::filesystem::path { return std::filesystem::path(tree.service_root()) / "runtime.json"; }

	auto read_record(const TemporaryTree& tree) -> boost::json::object
	{
		std::ifstream source(record_path(tree), std::ios::binary);

		std::ostringstream buffer;
		buffer << source.rdbuf();

		auto parsed = boost::json::parse(buffer.str());

		return parsed.as_object();
	}

	auto write_record(const TemporaryTree& tree, const boost::json::object& root) -> void
	{
		std::ofstream sink(record_path(tree), std::ios::binary | std::ios::trunc);
		sink << boost::json::serialize(root);
	}

	using TestSupport::deletion_is_enforced;

	struct Fixture
	{
		std::shared_ptr<Install::ReleaseInstaller> installer;
		std::shared_ptr<FakeSupervisor> supervisor;
		std::shared_ptr<DeploymentEngine> engine;
	};

	auto make_fixture(const TemporaryTree& tree, const std::string& executable = "app.exe", bool verified = false, ServiceSpec service = {}) -> Fixture
	{
		Install::InstallOptions install_options;
		install_options.service_root = tree.service_root();
		install_options.keep_previous_releases = 2;
		install_options.require_verified_download = verified;

		service.executable = executable;
		service.stop_timeout = std::chrono::seconds(1);
		service.startup_timeout = std::chrono::seconds(2);

		Health::HealthCheckSpec health;
		health.kind = Health::CheckKind::Process;
		health.interval = std::chrono::milliseconds(10);
		health.timeout = std::chrono::milliseconds(50);
		health.success_threshold = 1;
		health.failure_threshold = 2;

		Fixture fixture;
		fixture.installer = std::make_shared<Install::ReleaseInstaller>(install_options);
		fixture.supervisor = std::make_shared<FakeSupervisor>();
		fixture.engine = std::make_shared<DeploymentEngine>(fixture.installer, fixture.supervisor, service, health);

		return fixture;
	}
}

TEST(DeploymentEngineTest, ApplyInstallsActivatesAndStartsTheRelease)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	const auto applied = fixture.engine->apply("rel_1", tree.stage("rel_1"));
	ASSERT_TRUE(applied.has_value()) << (applied.has_value() ? "" : applied.error());

	auto state = fixture.installer->state();
	ASSERT_TRUE(state.has_value());
	EXPECT_EQ(state.value().active, "rel_1");

	ASSERT_EQ(fixture.supervisor->started().size(), 1u);
	EXPECT_NE(std::filesystem::path(fixture.supervisor->started().at(0)).generic_string().find("releases/rel_1/app.exe"), std::string::npos)
		<< fixture.supervisor->started().at(0);
	EXPECT_TRUE(fixture.engine->running());
	EXPECT_NE(fixture.engine->last_detail().find("rel_1"), std::string::npos);
}

TEST(DeploymentEngineTest, ApplyStopsTheRunningReleaseBeforeSwitching)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
	ASSERT_TRUE(fixture.engine->apply("rel_2", tree.stage("rel_2")).has_value());

	EXPECT_EQ(fixture.supervisor->stopped().size(), 1u);
	ASSERT_EQ(fixture.supervisor->started().size(), 2u);

	auto state = fixture.installer->state();
	ASSERT_TRUE(state.has_value());
	EXPECT_EQ(state.value().active, "rel_2");
	EXPECT_EQ(state.value().previous, "rel_1");
}

TEST(DeploymentEngineTest, ApplyRollsBackWhenTheNewReleaseIsNotReady)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());

	fixture.supervisor->exit_immediately();

	const auto applied = fixture.engine->apply("rel_2", tree.stage("rel_2"));
	ASSERT_FALSE(applied.has_value());
	EXPECT_NE(applied.error().find("rolled back to 'rel_1'"), std::string::npos) << applied.error();

	auto state = fixture.installer->state();
	ASSERT_TRUE(state.has_value());
	EXPECT_EQ(state.value().active, "rel_1");
}

TEST(DeploymentEngineTest, ApplyReportsWhenThereIsNoRollbackTarget)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	fixture.supervisor->exit_immediately();

	const auto applied = fixture.engine->apply("rel_1", tree.stage("rel_1"));

	ASSERT_FALSE(applied.has_value());
	EXPECT_NE(applied.error().find("no rollback target"), std::string::npos) << applied.error();
}

TEST(DeploymentEngineTest, ApplyRollsBackWhenTheProcessDoesNotStart)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
	fixture.supervisor->fail_start();

	const auto applied = fixture.engine->apply("rel_2", tree.stage("rel_2"));

	ASSERT_FALSE(applied.has_value());
	EXPECT_NE(applied.error().find("cannot start"), std::string::npos) << applied.error();
}

TEST(DeploymentEngineTest, ApplyLeavesTheRunningServiceAloneWhenInstallFails)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
	const auto stops_before = fixture.supervisor->stopped().size();

	const auto applied = fixture.engine->apply("rel_absent", (std::filesystem::temp_directory_path() / "yirang-absent-source").string());

	ASSERT_FALSE(applied.has_value());
	EXPECT_EQ(fixture.supervisor->stopped().size(), stops_before) << "설치 실패인데 서비스를 내렸다";

	auto state = fixture.installer->state();
	ASSERT_TRUE(state.has_value());
	EXPECT_EQ(state.value().active, "rel_1");
}

TEST(DeploymentEngineTest, ApplyFailsWhenTheExecutableIsMissingFromTheRelease)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree, "missing.exe");

	const auto applied = fixture.engine->apply("rel_1", tree.stage("rel_1"));

	ASSERT_FALSE(applied.has_value());
	EXPECT_NE(applied.error().find("missing.exe"), std::string::npos) << applied.error();
}

TEST(DeploymentEngineTest, ApplyRequiresAConfiguredExecutable)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree, "");

	const auto applied = fixture.engine->apply("rel_1", tree.stage("rel_1"));

	ASSERT_FALSE(applied.has_value());
	EXPECT_NE(applied.error().find("service.executable"), std::string::npos);
}

TEST(DeploymentEngineTest, ApplyRejectsAnAbsoluteExecutablePath)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree, "/bin/echo");

	const auto applied = fixture.engine->apply("rel_1", tree.stage("rel_1"));

	ASSERT_FALSE(applied.has_value());
	EXPECT_NE(applied.error().find("inside the release"), std::string::npos) << applied.error();
	EXPECT_TRUE(fixture.supervisor->stopped().empty()) << "설정 오류인데 서비스를 내렸다";
}

TEST(DeploymentEngineTest, ApplyRejectsAnExecutablePathThatEscapesTheRelease)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree, "../escape.exe");

	const auto applied = fixture.engine->apply("rel_1", tree.stage("rel_1"));

	ASSERT_FALSE(applied.has_value());
	EXPECT_NE(applied.error().find("inside the release"), std::string::npos) << applied.error();
	EXPECT_TRUE(fixture.supervisor->stopped().empty()) << "설정 오류인데 서비스를 내렸다";
}

TEST(DeploymentEngineTest, RestartStopsAndStartsTheActiveRelease)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());

	const auto starts_before = fixture.supervisor->started().size();
	const auto stops_before = fixture.supervisor->stopped().size();

	const auto restarted = fixture.engine->restart();
	ASSERT_TRUE(restarted.has_value()) << (restarted.has_value() ? "" : restarted.error());

	EXPECT_EQ(fixture.supervisor->stopped().size(), stops_before + 1) << "재시작이 기존 인스턴스를 내리지 않았다";
	EXPECT_EQ(fixture.supervisor->started().size(), starts_before + 1);

	auto state = fixture.installer->state();
	ASSERT_TRUE(state.has_value());
	EXPECT_EQ(state.value().active, "rel_1") << "재시작이 활성 릴리스를 바꿨다";
}

TEST(DeploymentEngineTest, RestartFailsWhenNoReleaseIsActive)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	const auto restarted = fixture.engine->restart();

	ASSERT_FALSE(restarted.has_value());
	EXPECT_EQ(restarted.error(), kNoActiveRelease);
}

TEST(DeploymentEngineTest, ActiveReleaseDirectoryPointsAtTheActiveRelease)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	EXPECT_FALSE(fixture.engine->active_release_directory().has_value()) << "활성 릴리스가 없는데 경로를 돌려줬다";

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());

	const auto directory = fixture.engine->active_release_directory();
	ASSERT_TRUE(directory.has_value()) << (directory.has_value() ? "" : directory.error());
	EXPECT_EQ(directory.value(), fixture.installer->release_directory("rel_1"));
}

TEST(DeploymentEngineTest, RollbackToSwitchesAndRestarts)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
	ASSERT_TRUE(fixture.engine->apply("rel_2", tree.stage("rel_2")).has_value());

	const auto reverted = fixture.engine->rollback_to("rel_1");
	ASSERT_TRUE(reverted.has_value()) << (reverted.has_value() ? "" : reverted.error());

	auto state = fixture.installer->state();
	ASSERT_TRUE(state.has_value());
	EXPECT_EQ(state.value().active, "rel_1");
	EXPECT_EQ(fixture.supervisor->started().size(), 3u);
}

TEST(DeploymentEngineTest, RollbackRestartsTheActiveReleaseWhenActivationFails)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
	ASSERT_TRUE(fixture.engine->apply("rel_2", tree.stage("rel_2")).has_value());
	std::filesystem::create_directory(std::filesystem::path(tree.service_root()) / "state.json.tmp");

	const auto reverted = fixture.engine->rollback_to("rel_1");
	ASSERT_FALSE(reverted.has_value());
	EXPECT_NE(reverted.error().find("cannot activate"), std::string::npos) << reverted.error();
	EXPECT_NE(reverted.error().find("previous release restarted"), std::string::npos) << reverted.error();
	EXPECT_TRUE(fixture.engine->running());
	ASSERT_EQ(fixture.supervisor->started().size(), 3u);
	EXPECT_NE(std::filesystem::path(fixture.supervisor->started().back()).generic_string().find("releases/rel_2/app.exe"), std::string::npos);

	const auto state = fixture.installer->state();
	ASSERT_TRUE(state.has_value());
	EXPECT_EQ(state.value().active, "rel_2");
	EXPECT_EQ(read_record(tree).at("release_id").as_string(), "rel_2");
}

TEST(DeploymentEngineTest, RollbackReportsWhenActivationAndRecoveryBothFail)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
	ASSERT_TRUE(fixture.engine->apply("rel_2", tree.stage("rel_2")).has_value());
	std::filesystem::create_directory(std::filesystem::path(tree.service_root()) / "state.json.tmp");
	fixture.supervisor->fail_start();

	const auto reverted = fixture.engine->rollback_to("rel_1");
	ASSERT_FALSE(reverted.has_value());
	EXPECT_NE(reverted.error().find("cannot activate"), std::string::npos) << reverted.error();
	EXPECT_NE(reverted.error().find("previous release did not restart"), std::string::npos) << reverted.error();
	EXPECT_FALSE(fixture.engine->running());
	const auto state = fixture.installer->state();
	ASSERT_TRUE(state.has_value());
	EXPECT_EQ(state.value().active, "rel_2");
}

TEST(DeploymentEngineTest, StartActiveRunsWithRelativeServiceAndWorkingDirectories)
{
	for (const auto explicit_working_directory : { false, true })
	{
		SCOPED_TRACE(explicit_working_directory);
		TemporaryTree tree;
#ifdef _WIN32
		const auto source = tree.stage("rel_1");
		std::filesystem::copy_file(TestSupport::fixture_path(), std::filesystem::path(source) / "app.exe", std::filesystem::copy_options::overwrite_existing);
#else
		const auto source = tree.stage("rel_1", "app.sh");
		{
			std::ofstream script(std::filesystem::path(source) / "app.sh", std::ios::trunc);
			script << "#!/bin/sh\nprintf ready > started.txt\nexec /bin/sleep 30\n";
		}
#endif

		Install::InstallOptions install_options;
		install_options.service_root = std::filesystem::relative(tree.service_root()).string();
		auto installer = std::make_shared<Install::ReleaseInstaller>(install_options);
		ASSERT_TRUE(installer->install("rel_1", source).has_value());
		ASSERT_TRUE(installer->activate("rel_1").has_value());

		ServiceSpec service;
#ifdef _WIN32
		service.executable = "app.exe";
		service.arguments = { "mark" };
#else
		service.executable = "app.sh";
#endif
		service.stop_timeout = std::chrono::seconds(1);
		if (explicit_working_directory)
		{
			service.working_directory = install_options.service_root;
		}
		auto supervisor = std::make_shared<Process::NativeProcessSupervisor>();
		DeploymentEngine engine(installer, supervisor, service, Health::HealthCheckSpec{});
		struct StopGuard
		{
			DeploymentEngine& engine;
			~StopGuard(void) { (void)engine.stop(); }
		} guard{ engine };

		const auto resumed = engine.start_active();
		ASSERT_TRUE(resumed.has_value()) << (resumed.has_value() ? "" : resumed.error());
		const auto expected_directory = explicit_working_directory ? tree.service_root() : installer->release_directory("rel_1");
		const auto marker = std::filesystem::path(expected_directory) / "started.txt";
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!std::filesystem::exists(marker) && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		EXPECT_TRUE(std::filesystem::exists(marker));
		EXPECT_TRUE(engine.running());
		EXPECT_TRUE(engine.stop().has_value());
	}
}

TEST(DeploymentEngineTest, RollbackToRefusesAReleaseThatIsNotInstalled)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	const auto reverted = fixture.engine->rollback_to("rel_absent");

	ASSERT_FALSE(reverted.has_value());
	EXPECT_NE(reverted.error().find("not installed"), std::string::npos);
}

TEST(DeploymentEngineTest, StartActiveRelaunchesFromRecordedState)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());

	auto restarted = make_fixture(tree);
	const auto resumed = restarted.engine->start_active();

	ASSERT_TRUE(resumed.has_value()) << (resumed.has_value() ? "" : resumed.error());
	ASSERT_EQ(restarted.supervisor->started().size(), 1u);
	EXPECT_NE(std::filesystem::path(restarted.supervisor->started().at(0)).generic_string().find("releases/rel_1/app.exe"), std::string::npos);
}

TEST(DeploymentEngineTest, StartActiveFailsWhenNothingIsActive)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	const auto resumed = fixture.engine->start_active();

	ASSERT_FALSE(resumed.has_value());
	EXPECT_NE(resumed.error().find("no active release"), std::string::npos);
}

TEST(DeploymentEngineTest, ApplyAbortsWhenTheRunningServiceWillNotStop)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
	fixture.supervisor->fail_stop();

	const auto applied = fixture.engine->apply("rel_2", tree.stage("rel_2"));

	ASSERT_FALSE(applied.has_value());
	EXPECT_NE(applied.error().find("cannot stop"), std::string::npos) << applied.error();

	auto state = fixture.installer->state();
	ASSERT_TRUE(state.has_value());
	EXPECT_EQ(state.value().active, "rel_1") << "중단 실패인데 포인터를 교체했다";
}

TEST(DeploymentEngineTest, ApplyMakesTheExecutableRunnable)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	const auto source = tree.stage("rel_1");

	std::error_code error;
	std::filesystem::permissions(std::filesystem::path(source) / "app.exe",
								 std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::group_read
									 | std::filesystem::perms::others_read,
								 std::filesystem::perm_options::replace, error);
	ASSERT_FALSE(error) << error.message();

	const auto applied = fixture.engine->apply("rel_1", source);
	ASSERT_TRUE(applied.has_value()) << (applied.has_value() ? "" : applied.error());

	const auto installed = std::filesystem::path(fixture.installer->release_directory("rel_1")) / "app.exe";
	const auto mode = std::filesystem::status(installed, error).permissions();

	ASSERT_FALSE(error) << error.message();
	EXPECT_NE((mode & std::filesystem::perms::owner_exec), std::filesystem::perms::none) << "설치본에 실행 권한이 없다";
}

TEST(DeploymentEngineTest, ApplyRecordsTheRunningInstance)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
	ASSERT_TRUE(std::filesystem::exists(record_path(tree)));

	const auto recorded = read_record(tree);

	EXPECT_EQ(recorded.at("release_id").as_string(), "rel_1");
	EXPECT_EQ(recorded.at("process_id").as_int64(), 1);
	EXPECT_EQ(recorded.at("start_token").as_int64(), 1001);
	EXPECT_FALSE(recorded.at("boot_identity").as_string().empty());
}

TEST(DeploymentEngineTest, StopRemovesTheRecord)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
	ASSERT_TRUE(fixture.engine->stop().has_value());

	EXPECT_FALSE(std::filesystem::exists(record_path(tree)));
}

TEST(DeploymentEngineTest, StartActiveAdoptsTheRecordedInstanceInsteadOfStartingASecond)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());

	auto restarted = make_fixture(tree);
	restarted.supervisor->already_running(1, 1001);

	const auto resumed = restarted.engine->start_active();

	ASSERT_TRUE(resumed.has_value()) << (resumed.has_value() ? "" : resumed.error());
	EXPECT_TRUE(restarted.supervisor->started().empty());
	EXPECT_EQ(restarted.supervisor->adopted(), std::vector<int64_t>{ 1 });
	EXPECT_TRUE(restarted.engine->running());
	EXPECT_NE(restarted.engine->last_detail().find("adopted"), std::string::npos) << restarted.engine->last_detail();
}

TEST(DeploymentEngineTest, StartActiveLaunchesWhenTheRecordedInstanceIsGone)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());

	auto restarted = make_fixture(tree);

	const auto resumed = restarted.engine->start_active();

	ASSERT_TRUE(resumed.has_value()) << (resumed.has_value() ? "" : resumed.error());
	ASSERT_EQ(restarted.supervisor->started().size(), 1u);
	EXPECT_EQ(restarted.supervisor->adopted(), std::vector<int64_t>{ 1 });
	EXPECT_TRUE(restarted.supervisor->stopped().empty());
}

TEST(DeploymentEngineTest, StartActiveRefusesToAdoptWhenTheStartTokenDoesNotMatch)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());

	auto restarted = make_fixture(tree);
	restarted.supervisor->already_running(1, 4242);

	const auto resumed = restarted.engine->start_active();

	ASSERT_TRUE(resumed.has_value()) << (resumed.has_value() ? "" : resumed.error());
	EXPECT_TRUE(restarted.supervisor->stopped().empty());
	ASSERT_EQ(restarted.supervisor->started().size(), 1u);

	const auto recorded = read_record(tree);
	EXPECT_EQ(recorded.at("process_id").as_int64(), 2);
}

TEST(DeploymentEngineTest, StartActiveUsesPlatformProcessIdentityWhenBootMarkerChanges)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());

	auto stale = read_record(tree);
	stale["boot_identity"] = "0.000000";
	write_record(tree, stale);

	auto restarted = make_fixture(tree);
	restarted.supervisor->already_running(1, 1001);

	const auto resumed = restarted.engine->start_active();

	ASSERT_TRUE(resumed.has_value()) << (resumed.has_value() ? "" : resumed.error());
#ifdef _WIN32
	EXPECT_EQ(restarted.supervisor->adopted(), std::vector<int64_t>{ 1 });
	EXPECT_TRUE(restarted.supervisor->started().empty());
#else
	EXPECT_TRUE(restarted.supervisor->adopted().empty());
	EXPECT_EQ(restarted.supervisor->started().size(), 1u);
#endif
	EXPECT_TRUE(restarted.supervisor->stopped().empty());
}

TEST(DeploymentEngineTest, StartActiveStopsAnAdoptedInstanceOfAnotherRelease)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
	ASSERT_TRUE(fixture.installer->install("rel_2", tree.stage("rel_2")).has_value());
	ASSERT_TRUE(fixture.installer->activate("rel_2").has_value());

	auto restarted = make_fixture(tree);
	restarted.supervisor->already_running(1, 1001);

	const auto resumed = restarted.engine->start_active();

	ASSERT_TRUE(resumed.has_value()) << (resumed.has_value() ? "" : resumed.error());
	EXPECT_EQ(restarted.supervisor->adopted(), std::vector<int64_t>{ 1 });
	EXPECT_EQ(restarted.supervisor->stopped(), std::vector<int64_t>{ 1 });
	ASSERT_EQ(restarted.supervisor->started().size(), 1u);
	EXPECT_NE(std::filesystem::path(restarted.supervisor->started().at(0)).generic_string().find("releases/rel_2/app.exe"), std::string::npos);

	const auto recorded = read_record(tree);
	EXPECT_EQ(recorded.at("release_id").as_string(), "rel_2");
}

TEST(DeploymentEngineTest, ApplyStopsTheAdoptedInstance)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());

	auto restarted = make_fixture(tree);
	restarted.supervisor->already_running(1, 1001);
	ASSERT_TRUE(restarted.engine->start_active().has_value());

	const auto applied = restarted.engine->apply("rel_2", tree.stage("rel_2"));

	ASSERT_TRUE(applied.has_value()) << (applied.has_value() ? "" : applied.error());
	EXPECT_EQ(restarted.supervisor->stopped(), std::vector<int64_t>{ 1 });
	ASSERT_EQ(restarted.supervisor->started().size(), 1u);
}

TEST(DeploymentEngineTest, StartActiveIgnoresACorruptedRecordAndStartsTheActiveRelease)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());

	{
		std::ofstream sink(record_path(tree), std::ios::binary | std::ios::trunc);
		sink << R"({"release_id":"rel_1","process_)";
	}

	auto restarted = make_fixture(tree);
	restarted.supervisor->already_running(1, 1001);

	const auto resumed = restarted.engine->start_active();

	ASSERT_TRUE(resumed.has_value()) << (resumed.has_value() ? "" : resumed.error());
	EXPECT_TRUE(restarted.supervisor->adopted().empty());
	ASSERT_EQ(restarted.supervisor->started().size(), 1u);
	EXPECT_EQ(read_record(tree).at("process_id").as_int64(), 2);
}

TEST(DeploymentEngineTest, ApplyKeepsTheRunningInstanceWhenStopFailsAndDoesNotStartASecond)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());

	fixture.supervisor->fail_stop();

	ASSERT_FALSE(fixture.engine->apply("rel_2", tree.stage("rel_2")).has_value());
	ASSERT_FALSE(fixture.engine->apply("rel_3", tree.stage("rel_3")).has_value());

	EXPECT_EQ(fixture.supervisor->started().size(), 1u) << "중단이 실패했는데 새 인스턴스를 띄웠다";
	EXPECT_EQ(read_record(tree).at("process_id").as_int64(), 1);
}

TEST(DeploymentEngineTest, LaunchReportsWhenTheInstanceCannotBeRecorded)
{
	if (!deletion_is_enforced())
	{
		GTEST_SKIP() << "this filesystem does not enforce directory write permission";
	}

	TemporaryTree tree;
	auto fixture = make_fixture(tree);

	ASSERT_TRUE(fixture.installer->install("rel_1", tree.stage("rel_1")).has_value());
	ASSERT_TRUE(fixture.installer->activate("rel_1").has_value());

	std::error_code ignored;
	std::filesystem::permissions(tree.service_root(), std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec, ignored);

	const auto resumed = fixture.engine->start_active();

	std::filesystem::permissions(tree.service_root(), std::filesystem::perms::owner_all, std::filesystem::perm_options::add, ignored);

	ASSERT_FALSE(resumed.has_value());
	EXPECT_NE(resumed.error().find("cannot record"), std::string::npos) << resumed.error();
	EXPECT_FALSE(fixture.engine->running());
	EXPECT_EQ(fixture.supervisor->started().size(), 1u);
}

TEST(DeploymentEngineTest, ManualRollbackRestoresReadyServiceOnStartOrReadinessFailure)
{
	for (const auto start_fails : { true, false })
	{
		TemporaryTree tree;
		auto fixture = make_fixture(tree);
		ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
		ASSERT_TRUE(fixture.engine->apply("rel_2", tree.stage("rel_2")).has_value());
		if (start_fails)
		{
			fixture.supervisor->fail_next_start();
		}
		else
		{
			fixture.supervisor->exit_on_next_start();
		}

		const auto result = fixture.engine->rollback_to("rel_1");
		ASSERT_FALSE(result.has_value());
		EXPECT_NE(result.error().find(start_fails ? "cannot start" : "did not become ready"), std::string::npos);
		EXPECT_NE(result.error().find("rolled back to 'rel_2' and confirmed readiness"), std::string::npos);
		EXPECT_EQ(fixture.supervisor->started().size(), 4u);
		EXPECT_TRUE(fixture.engine->running());
		const auto state = fixture.installer->state();
		ASSERT_TRUE(state.has_value());
		EXPECT_EQ(state->active, "rel_2");
		EXPECT_EQ(read_record(tree).at("release_id").as_string(), "rel_2");
		EXPECT_GT(read_record(tree).at("process_id").as_int64(), 2);
		EXPECT_TRUE(state->recovery.empty());
		const auto now = std::chrono::steady_clock::now();
		for (int i = 0; i < 4; ++i)
		{
			fixture.supervisor->terminate_current();
			EXPECT_EQ(fixture.engine->watchdog(now + std::chrono::seconds(i)).has_value(), i < 3);
		}
		EXPECT_EQ(fixture.installer->state()->active, "rel_2");
	}
}

TEST(DeploymentEngineTest, FailedRecoveryDoesNotRecurseOrLeaveAStaleRuntimeRecord)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
	ASSERT_TRUE(fixture.engine->apply("rel_2", tree.stage("rel_2")).has_value());
	fixture.supervisor->exit_immediately();

	const auto result = fixture.engine->rollback_to("rel_1");
	ASSERT_FALSE(result.has_value());
	EXPECT_NE(result.error().find("recovery did not become ready"), std::string::npos);
	EXPECT_FALSE(fixture.engine->running());
	EXPECT_FALSE(std::filesystem::exists(record_path(tree)));
	EXPECT_EQ(fixture.supervisor->started().size(), 4u);
}

TEST(DeploymentEngineTest, ApplyingOrRollingBackToTheLiveVersionDoesNotRestartItEvenAfterAdoption)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
	ASSERT_TRUE(fixture.engine->apply("rel_1", tree.stage("rel_1")).has_value());
	ASSERT_TRUE(fixture.engine->rollback_to("rel_1").has_value());
	auto resumed = make_fixture(tree);
	resumed.supervisor->already_running(1, 1001);
	ASSERT_TRUE(resumed.engine->start_active().has_value());
	ASSERT_TRUE(resumed.engine->apply("rel_1", "cache-removed").has_value());
	EXPECT_EQ(fixture.supervisor->started().size(), 1u);
	EXPECT_TRUE(fixture.supervisor->stopped().empty());
	EXPECT_TRUE(resumed.supervisor->started().empty());
	EXPECT_TRUE(resumed.supervisor->stopped().empty());
	EXPECT_EQ(read_record(tree).at("process_id").as_int64(), 1);
}

TEST(DeploymentEngineTest, BlocksLaunchIfTheRecordCannotBeReadOrWritten)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.installer->install("v1", tree.stage("v1")).has_value());
	ASSERT_TRUE(fixture.installer->activate("v1").has_value());
	std::filesystem::create_directory(record_path(tree));
	EXPECT_FALSE(fixture.engine->start_active().has_value());
	EXPECT_TRUE(fixture.supervisor->started().empty());
	std::filesystem::remove(record_path(tree));
	std::filesystem::create_directory(tree.path("service/runtime.json.tmp"));
	auto result = fixture.engine->start_active();
	ASSERT_FALSE(result.has_value());
	EXPECT_TRUE(result.error().contains("cannot record"));
	EXPECT_FALSE(fixture.engine->running());
	EXPECT_TRUE(fixture.supervisor->stopped().empty());
}

TEST(DeploymentEngineTest, WatchdogRestartsAndRevertsRepeatedCrashesOnlyOnce)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	auto now = std::chrono::steady_clock::now();
	ASSERT_TRUE(fixture.engine->watchdog(now)->empty());
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	ASSERT_TRUE(fixture.engine->apply("v2", tree.stage("v2")).has_value());
	EXPECT_TRUE(fixture.engine->watchdog(now)->empty());
	for (int failure = 1; failure <= 4; ++failure)
	{
		now += std::chrono::seconds(1);
		fixture.supervisor->terminate_current();
		const auto action = fixture.engine->watchdog(now);
		ASSERT_TRUE(action.has_value()) << action.error();
		EXPECT_FALSE(action->empty());
		EXPECT_TRUE(fixture.engine->running());
		EXPECT_EQ(fixture.installer->state()->active, failure == 4 ? "v1" : "v2");
	}
	for (int failure = 1; failure <= 3; ++failure)
	{
		now += std::chrono::seconds(1);
		fixture.supervisor->terminate_current();
		const auto action = fixture.engine->watchdog(now);
		EXPECT_EQ(action.has_value(), failure < 3);
	}
	EXPECT_FALSE(fixture.engine->running());
	EXPECT_TRUE(fixture.engine->watchdog(now)->empty());
	EXPECT_EQ(fixture.installer->state()->active, "v1");
}

TEST(DeploymentEngineTest, WatchdogDoesNotTreatUnknownStatusOrIntentionalStopAsACrash)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	auto now = std::chrono::steady_clock::now();
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	fixture.supervisor->uncertain();
	EXPECT_FALSE(fixture.engine->watchdog(now).has_value());
	EXPECT_TRUE(fixture.supervisor->stopped().empty());
	ASSERT_TRUE(fixture.engine->stop().has_value());
	EXPECT_TRUE(fixture.engine->watchdog(now)->empty());
	EXPECT_EQ(fixture.supervisor->started().size(), 1u);
}

TEST(DeploymentEngineTest, WatchdogRetriesFailedLaunchAndExpiresOldCrashes)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	auto now = std::chrono::steady_clock::now();
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	fixture.supervisor->terminate_current();
	fixture.supervisor->fail_next_start();
	EXPECT_FALSE(fixture.engine->watchdog(now).has_value());
	EXPECT_FALSE(fixture.engine->running());
	ASSERT_TRUE(fixture.engine->watchdog(now + std::chrono::seconds(1)).has_value());
	for (int attempt = 1; attempt <= 4; ++attempt)
	{
		fixture.supervisor->terminate_current();
		ASSERT_TRUE(fixture.engine->watchdog(now + std::chrono::seconds(61 * attempt)).has_value());
		EXPECT_TRUE(fixture.engine->running());
	}
}

TEST(DeploymentEngineTest, RestartFinishesInterruptedActivationWithoutDuplicateProcess)
{
	TemporaryTree tree;
	auto first = make_fixture(tree);
	ASSERT_TRUE(first.engine->apply("v1", tree.stage("v1")).has_value());
	ASSERT_TRUE(first.installer->activate("v1", true).has_value());
	ASSERT_TRUE(first.installer->state()->pending_readiness);

	auto resumed = make_fixture(tree);
	resumed.supervisor->already_running(1, 1001);
	ASSERT_TRUE(resumed.engine->start_active().has_value());
	EXPECT_TRUE(resumed.supervisor->started().empty());
	EXPECT_FALSE(resumed.installer->state()->pending_readiness);
	EXPECT_TRUE(resumed.engine->running());
}

TEST(DeploymentEngineTest, RestartRollsBackWhenInterruptedActivationFailsReadiness)
{
	TemporaryTree tree;
	auto original = make_fixture(tree);
	ASSERT_TRUE(original.engine->apply("v1", tree.stage("v1")).has_value());
	ASSERT_TRUE(original.engine->stop().has_value());
	ASSERT_TRUE(original.installer->install("v2", tree.stage("v2")).has_value());
	ASSERT_TRUE(original.installer->activate("v2", true).has_value());

	auto resumed = make_fixture(tree);
	resumed.supervisor->exit_on_next_start();
	auto result = resumed.engine->start_active();
	ASSERT_FALSE(result.has_value());
	EXPECT_TRUE(result.error().contains("confirmed readiness"));
	EXPECT_EQ(resumed.installer->state()->active, "v1");
	EXPECT_FALSE(resumed.installer->state()->pending_readiness);
	EXPECT_TRUE(resumed.engine->running());
}

TEST(DeploymentEngineTest, UncertainAdoptionPreservesTheRecordAndBlocksNewProcesses)
{
	TemporaryTree tree;
	auto first = make_fixture(tree);
	ASSERT_TRUE(first.engine->apply("v1", tree.stage("v1")).has_value());
	auto resumed = make_fixture(tree);
	resumed.supervisor->fail_adopt();
	EXPECT_FALSE(resumed.engine->start_active().has_value());
	EXPECT_FALSE(resumed.engine->restart().has_value());
	EXPECT_FALSE(resumed.engine->apply("v2", tree.stage("v2")).has_value());
	EXPECT_FALSE(resumed.engine->rollback_to("v1").has_value());
	EXPECT_TRUE(resumed.supervisor->stopped().empty());
	EXPECT_TRUE(resumed.supervisor->started().empty());
	EXPECT_EQ(read_record(tree).at("release_id").as_string(), "v1");
	EXPECT_EQ(resumed.installer->state()->active, "v1");
}

TEST(DeploymentEngineTest, WatchdogDoesNotReapplyTheFailedCandidateAfterRecovery)
{
	TemporaryTree tree;
	auto before = make_fixture(tree);
	ASSERT_TRUE(before.engine->apply("v1", tree.stage("v1")).has_value());
	ASSERT_TRUE(before.engine->apply("v2", tree.stage("v2")).has_value());
	before.supervisor->exit_on_next_start();
	ASSERT_FALSE(before.engine->apply("v3", tree.stage("v3")).has_value());
	ASSERT_EQ(before.installer->state()->active, "v2");
	EXPECT_EQ(before.installer->state()->previous, "v3");
	EXPECT_EQ(before.installer->state()->recovery, "v1");
	ASSERT_TRUE(before.engine->stop().has_value());

	const auto v1 = std::filesystem::path(before.installer->release_directory("v1"));
	std::filesystem::rename(v1, v1.parent_path() / ".retired-v1");
	auto after = make_fixture(tree);
	ASSERT_TRUE(after.engine->start_active().has_value());
	ASSERT_TRUE(std::filesystem::is_directory(v1));
	auto now = std::chrono::steady_clock::now();
	for (int failure = 1; failure <= 4; ++failure)
	{
		after.supervisor->terminate_current();
		now += std::chrono::seconds(1);
		ASSERT_TRUE(after.engine->watchdog(now).has_value());
	}
	EXPECT_EQ(after.installer->state()->active, "v1");
	EXPECT_TRUE(after.engine->running());
}

TEST(DeploymentEngineTest, SameVersionRetriesTheReadinessCommitBeforeSuccess)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	auto source = tree.stage("v1");
	ASSERT_TRUE(fixture.engine->apply("v1", source).has_value());
	ASSERT_TRUE(fixture.engine->restart().has_value());
	ASSERT_TRUE(fixture.installer->activate("v1", true).has_value());
	std::filesystem::create_directory(tree.path("service/state.json.tmp"));
	ASSERT_FALSE(fixture.engine->apply("v1", source).has_value());
	ASSERT_TRUE(fixture.installer->state()->pending_readiness);
	ASSERT_TRUE(std::filesystem::remove(tree.path("service/state.json.tmp")));
	ASSERT_TRUE(fixture.engine->apply("v1", source).has_value());
	EXPECT_FALSE(fixture.installer->state()->pending_readiness);
	EXPECT_EQ(fixture.supervisor->started().size(), 2u);
	EXPECT_NE(fixture.engine->last_detail().find("ready"), std::string::npos);
	EXPECT_NE(fixture.engine->last_detail().find("v1"), std::string::npos);
}

TEST(DeploymentEngineTest, SameReleaseReplacementKeepsLastWorkingFilesUntilReady)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree, "app.exe", true);
	const auto source = tree.stage("v1");
	const auto hash = Release::ReleaseManifest::file_sha256(tree.path("cache/v1/app.exe"));
	ASSERT_TRUE(hash.has_value());
	tree.write("cache/v1/.yirang-checksums.json", boost::json::serialize(boost::json::object{ { "app.exe", *hash } }));
	ASSERT_TRUE(fixture.engine->apply("v1", source, "initial").has_value());
	tree.write("service/releases/v1/app.exe", "custom");
	ASSERT_TRUE(fixture.engine->confirm_redelivery("v1", "initial").has_value());
	EXPECT_FALSE(fixture.engine->confirm_redelivery("v1", "other").has_value());
	EXPECT_EQ(fixture.supervisor->started().size(), 1u);
	fixture.supervisor->exit_on_next_start();
	const auto failed = fixture.engine->apply("v1", source, "replace");
	ASSERT_FALSE(failed.has_value());
	EXPECT_NE(failed.error().find("rolled back"), std::string::npos) << failed.error();
	EXPECT_TRUE(fixture.engine->running());
	EXPECT_EQ(tree.read("service/releases/v1/app.exe"), "custom");
	EXPECT_FALSE(fixture.engine->confirm_redelivery("v1", "replace").has_value());
	ASSERT_TRUE(fixture.engine->apply("v1", source, "retry").has_value());
	EXPECT_EQ(tree.read("service/releases/v1/app.exe"), "binary v1");
	EXPECT_FALSE(std::filesystem::exists(tree.path("service/releases/.retired-v1")));
	std::filesystem::remove_all(source);
	const auto stopped = fixture.supervisor->stopped();
	EXPECT_FALSE(fixture.engine->apply("v1", source, "missing-cache").has_value());
	EXPECT_EQ(fixture.supervisor->stopped(), stopped);
	EXPECT_TRUE(fixture.engine->confirm_redelivery("v1", "retry").has_value());
}

TEST(DeploymentEngineTest, InterruptedReplacementCanStillRestoreOriginalInstallation)
{
	for (const auto incomplete : { false, true })
	{
		TemporaryTree tree;
		auto first = make_fixture(tree);
		const auto source = tree.stage("v1");
		ASSERT_TRUE(first.engine->apply("v1", source).has_value());
		ASSERT_TRUE(first.engine->stop().has_value());
		tree.write("service/releases/v1/app.exe", "custom");
		ASSERT_TRUE(first.installer->stage("v1", source).has_value());
		ASSERT_TRUE(first.installer->replace_active("v1", "replace").has_value());
		ASSERT_EQ(tree.read("service/releases/.retired-v1/app.exe"), "custom");
		if (incomplete)
		{
			std::filesystem::rename(tree.path("service/releases/v1"), tree.path("service/releases/.staging-v1"));
		}
		auto second = make_fixture(tree);
		if (!incomplete)
		{
			second.supervisor->fail_next_start();
		}
		EXPECT_EQ(second.engine->start_active().has_value(), incomplete);
		EXPECT_TRUE(second.engine->running());
		EXPECT_EQ(tree.read("service/releases/v1/app.exe"), "custom");
		EXPECT_FALSE(second.installer->state()->pending_readiness);
		EXPECT_FALSE(second.engine->confirm_redelivery("v1", "replace").has_value());
	}
}

TEST(DeploymentEngineTest, DirectoryAliasesCannotReplaceAnActiveRelease)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	const auto other = tree.path("service/releases/V1");
	std::error_code error;
	if (!std::filesystem::exists(other))
	{
		std::filesystem::create_directory_symlink("v1", other, error);
		ASSERT_FALSE(error) << error.message();
	}
	EXPECT_FALSE(fixture.engine->apply("V1", tree.stage("other")).has_value());
	EXPECT_FALSE(fixture.engine->rollback_to("V1").has_value());
	EXPECT_TRUE(fixture.supervisor->stopped().empty());
	EXPECT_EQ(tree.read("service/releases/v1/app.exe"), "binary v1");
}

TEST(DeploymentEngineTest, FailedFirstInstallationCanBeAppliedAgainWithCorrectedBytes)
{
	for (const auto retry_restart : { false, true })
	{
		TemporaryTree tree;
		bool correcting = false;
		ServiceSpec service;
		service.on_stage = [&](std::string_view stage, const std::string&)
		{
			if (correcting && stage == "activate")
			{
				EXPECT_EQ(tree.read("service/releases/v1/app.exe"), "binary v1");
				EXPECT_EQ(tree.read("service/releases/.staging-v1/app.exe"), "corrected");
			}
		};
		auto fixture = make_fixture(tree, "app.exe", false, service);
		auto source = tree.stage("v1");
		fixture.supervisor->fail_next_start();
		ASSERT_FALSE(fixture.engine->apply("v1", source, "initial").has_value());
		ASSERT_TRUE(fixture.installer->state()->pending_readiness);
		if (retry_restart)
		{
			fixture.supervisor->exit_on_next_start();
			ASSERT_FALSE(fixture.engine->restart().has_value());
		}
		tree.write("cache/v1/app.exe", "corrected");
		correcting = true;
		auto result = fixture.engine->apply("v1", source, "corrected");
		ASSERT_TRUE(result.has_value()) << result.error();
		EXPECT_EQ(tree.read("service/releases/v1/app.exe"), "corrected");
		EXPECT_FALSE(fixture.installer->state()->pending_readiness);
		EXPECT_TRUE(fixture.engine->confirm_redelivery("v1", "corrected").has_value());
		EXPECT_FALSE(fixture.engine->confirm_redelivery("v1", "initial").has_value());
	}
}

TEST(DeploymentEngineTest, InterruptedRecoveryChecksReadinessAndNeverRestartsFailedCandidate)
{
	TemporaryTree tree;
	auto first = make_fixture(tree);
	ASSERT_TRUE(first.engine->apply("v1", tree.stage("v1")).has_value());
	ASSERT_TRUE(first.engine->stop().has_value());
	ASSERT_TRUE(first.installer->install("v2", tree.stage("v2")).has_value());
	ASSERT_TRUE(first.installer->activate("v2", true, "candidate").has_value());
	ASSERT_TRUE(first.installer->rollback(true).has_value());
	ASSERT_TRUE(first.installer->state()->restoring);

	auto second = make_fixture(tree);
	second.supervisor->exit_on_next_start();
	auto started = second.engine->start_active();
	ASSERT_FALSE(started.has_value());
	EXPECT_NE(started.error().find("recovery did not become ready"), std::string::npos);
	EXPECT_EQ(second.supervisor->started().size(), 1u);
	EXPECT_TRUE(second.installer->state()->pending_readiness);
	EXPECT_EQ(second.installer->state()->active, "v1");
	EXPECT_FALSE(second.installer->rollback(true).has_value());

	auto third = make_fixture(tree);
	ASSERT_TRUE(third.engine->start_active().has_value());
	auto active = third.installer->state();
	ASSERT_TRUE(active.has_value());
	EXPECT_EQ(active->active, "v1");
	EXPECT_TRUE(active->recovery.empty());
	EXPECT_FALSE(active->restoring);
	EXPECT_FALSE(active->pending_readiness);
}

TEST(DeploymentEngineTest, SameReleaseDetectsRemovedFilesButIgnoresRuntimeOutput)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree, "app.exe", true);
	auto source = tree.stage("v1");
	auto digest = Release::ReleaseManifest::file_sha256(tree.path("cache/v1/app.exe"));
	ASSERT_TRUE(digest.has_value());
	tree.write("cache/v1/app.json", "binary v1");
	boost::json::object entries{ { "app.exe", *digest }, { "app.json", *digest } };
	tree.write("cache/v1/.yirang-checksums.json", boost::json::serialize(entries));
	ASSERT_TRUE(fixture.engine->apply("v1", source, "initial").has_value());
	tree.write("service/releases/v1/runtime.log", "running");
	ASSERT_TRUE(fixture.engine->apply("v1", source, "same").has_value());
	EXPECT_EQ(fixture.supervisor->started().size(), 1u);
	ASSERT_TRUE(std::filesystem::remove(tree.path("cache/v1/app.exe")));
	entries.erase("app.exe");
	tree.write("cache/v1/.yirang-checksums.json", boost::json::serialize(entries));
	EXPECT_FALSE(fixture.engine->apply("v1", source, "incomplete").has_value());
	EXPECT_TRUE(fixture.supervisor->stopped().empty());
	tree.stage("v1");
	entries["app.exe"] = *digest;
	entries.erase("app.json");
	ASSERT_TRUE(std::filesystem::remove(tree.path("cache/v1/app.json")));
	tree.write("cache/v1/.yirang-checksums.json", boost::json::serialize(entries));
	const auto replaced = fixture.engine->apply("v1", source, "replace");
	ASSERT_TRUE(replaced.has_value()) << replaced.error();
	EXPECT_EQ(fixture.supervisor->started().size(), 2u);
	EXPECT_FALSE(std::filesystem::exists(tree.path("service/releases/v1/app.json")));
}

TEST(DeploymentEngineTest, FailedAdoptedStopCannotConfirmAnotherRelease)
{
	for (const bool pending : { false, true })
	{
		TemporaryTree tree;
		auto first = make_fixture(tree);
		ASSERT_TRUE(first.engine->apply("v1", tree.stage("v1")).has_value());
		ASSERT_TRUE(first.installer->install("v2", tree.stage("v2")).has_value());
		ASSERT_TRUE(first.installer->activate("v2", pending, "second").has_value());

		auto resumed = make_fixture(tree);
		resumed.supervisor->already_running(1, 1001);
		resumed.supervisor->fail_stop();
		ASSERT_FALSE(resumed.engine->start_active().has_value());
		EXPECT_FALSE(resumed.engine->running());
		EXPECT_FALSE(resumed.engine->confirm_redelivery("v2", "second").has_value());
		EXPECT_FALSE(resumed.engine->rollback_to("v2").has_value());
		EXPECT_FALSE(resumed.engine->apply("v2", tree.stage("v2")).has_value());
		EXPECT_EQ(resumed.installer->state()->pending_readiness, pending);
		EXPECT_EQ(read_record(tree).at("release_id").as_string(), "v1");
		EXPECT_TRUE(resumed.supervisor->started().empty());
	}
}

TEST(DeploymentEngineTest, ReapplyingARecoveryIDCannotOverwriteItsWorkingFiles)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree, "app.exe", true);
	auto cache = [&](const std::string& id, const std::string& contents)
	{
		const auto source = tree.stage(id);
		const auto binary = tree.write("cache/" + id + "/app.exe", contents);
		const auto digest = Release::ReleaseManifest::file_sha256(binary);
		tree.write("cache/" + id + "/.yirang-checksums.json", boost::json::serialize(boost::json::object{ { "app.exe", digest.value() } }));
		return source;
	};
	ASSERT_TRUE(fixture.engine->apply("v1", cache("v1", "original")).has_value());
	ASSERT_TRUE(fixture.engine->apply("v2", cache("v2", "active")).has_value());
	ASSERT_EQ(fixture.installer->state()->recovery, "v1");
	const auto stopped = fixture.supervisor->stopped();
	const auto result = fixture.engine->apply("v1", cache("v1", "untested"));
	EXPECT_FALSE(result.has_value());
	EXPECT_EQ(fixture.supervisor->stopped(), stopped);
	EXPECT_EQ(tree.read("service/releases/v1/app.exe"), "original");
	EXPECT_EQ(fixture.installer->state()->active, "v2");
	ASSERT_TRUE(fixture.engine->apply("v1", cache("v1", "original")).has_value());
	EXPECT_EQ(fixture.installer->state()->active, "v1");
	EXPECT_EQ(fixture.installer->state()->recovery, "v2");
}

TEST(DeploymentEngineTest, PendingReplacementPreservesTheOriginalUntilReadinessIsCommitted)
{
	for (const bool exited : { true, false })
	{
		TemporaryTree tree;
		const auto blocked = tree.path("service/state.json.tmp");
		bool replacing = false;
		ServiceSpec service;
		service.on_stage = [&](std::string_view stage, const std::string&)
		{
			if (replacing && stage == "launch")
			{
				EXPECT_TRUE(std::filesystem::create_directory(blocked));
			}
		};
		auto fixture = make_fixture(tree, "app.exe", false, service);
		const auto source = tree.stage("v1");
		ASSERT_TRUE(fixture.engine->apply("v1", source).has_value());
		ASSERT_TRUE(fixture.engine->stop().has_value());
		tree.write("service/releases/v1/app.exe", "original");
		replacing = true;
		ASSERT_FALSE(fixture.engine->apply("v1", source, "replacement").has_value());
		ASSERT_TRUE(fixture.installer->state()->replacing_active);
		replacing = false;
		ASSERT_TRUE(std::filesystem::remove(blocked));
		const auto stopped = fixture.supervisor->stopped();
		if (exited)
		{
			fixture.supervisor->terminate_current();
			EXPECT_FALSE(fixture.engine->rollback_to("v1").has_value());
		}
		else
		{
			EXPECT_FALSE(fixture.engine->apply("v2", tree.stage("v2")).has_value());
			EXPECT_FALSE(std::filesystem::exists(tree.path("service/releases/v2")));
		}
		EXPECT_EQ(fixture.supervisor->stopped(), stopped);
		ASSERT_TRUE(fixture.installer->state()->replacing_active);
		ASSERT_TRUE(fixture.installer->recover_interrupted().has_value());
		EXPECT_EQ(tree.read("service/releases/.retired-v1/app.exe"), "original");
		if (exited)
		{
			auto recovered = make_fixture(tree);
			recovered.supervisor->fail_next_start();
			EXPECT_FALSE(recovered.engine->start_active().has_value());
			EXPECT_TRUE(recovered.engine->running());
			EXPECT_EQ(tree.read("service/releases/v1/app.exe"), "original");
		}
		else
		{
			EXPECT_TRUE(fixture.engine->apply("v1", source).has_value());
			EXPECT_TRUE(fixture.engine->apply("v2", tree.stage("v2")).has_value());
			EXPECT_EQ(fixture.installer->state()->recovery, "v1");
		}
		EXPECT_FALSE(fixture.installer->state()->replacing_active);
	}
}

TEST(DeploymentEngineTest, RestartCannotConfirmAReplacementAfterItsOriginalWasRestored)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	const auto source = tree.stage("v1");
	ASSERT_TRUE(fixture.engine->apply("v1", source).has_value());
	ASSERT_TRUE(fixture.engine->stop().has_value());
	tree.write("service/releases/v1/app.exe", "original");
	ASSERT_TRUE(fixture.installer->stage("v1", source).has_value());
	ASSERT_TRUE(fixture.installer->replace_active("v1", "failed").has_value());
	const auto blocked = tree.path("service/state.json.tmp");
	ASSERT_TRUE(std::filesystem::create_directory(blocked));
	ASSERT_FALSE(fixture.installer->rollback(true).has_value());
	ASSERT_EQ(tree.read("service/releases/v1/app.exe"), "original");
	ASSERT_TRUE(fixture.installer->state()->replacing_active);
	EXPECT_FALSE(fixture.engine->restart().has_value());
	EXPECT_EQ(fixture.supervisor->started().size(), 1u);
	ASSERT_TRUE(std::filesystem::remove(blocked));

	ASSERT_TRUE(fixture.engine->restart().has_value());
	EXPECT_TRUE(fixture.engine->running());
	EXPECT_TRUE(fixture.installer->state()->request_id.empty());
	EXPECT_FALSE(fixture.engine->confirm_redelivery("v1", "failed").has_value());
}

TEST(DeploymentEngineTest, InvalidStartSettingsLeaveTheRunningServiceAlone)
{
	for (const auto missing_directory : { false, true })
	{
		SCOPED_TRACE(missing_directory);
		TemporaryTree tree;
		auto fixture = make_fixture(tree);
		ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
		ASSERT_TRUE(fixture.engine->apply("v2", tree.stage("v2")).has_value());
		const auto stopped = fixture.supervisor->stopped();

		ServiceSpec service;
		service.executable = "app.exe";
		Health::HealthCheckSpec health;
		health.interval = std::chrono::milliseconds(10);
		if (missing_directory)
		{
			service.working_directory = tree.path("absent");
		}
		else
		{
			health.kind = Health::CheckKind::Tcp;
			health.port = 127675;
		}
		DeploymentEngine engine(fixture.installer, fixture.supervisor, service, health);
		ASSERT_TRUE(engine.start_active().has_value());

		const auto* const expected = missing_directory ? "service.working_directory" : "got 127675";
		for (const auto& result : { engine.apply("v3", tree.stage("v3")), engine.rollback_to("v1"), engine.restart() })
		{
			ASSERT_FALSE(result.has_value());
			EXPECT_NE(result.error().find(expected), std::string::npos) << result.error();
		}
		EXPECT_EQ(fixture.supervisor->stopped(), stopped) << "설정 오류인데 서비스를 내렸다";
		EXPECT_TRUE(engine.running());
		EXPECT_EQ(fixture.installer->state()->active, "v2");
		EXPECT_FALSE(std::filesystem::exists(tree.path("service/releases/v3")));
	}
}

TEST(DeploymentEngineTest, InvalidHealthPortDoesNotKeepAStoppedServiceDown)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());

	ServiceSpec service;
	service.executable = "app.exe";
	Health::HealthCheckSpec health;
	health.kind = Health::CheckKind::Tcp;
	health.interval = std::chrono::milliseconds(10);
	DeploymentEngine engine(fixture.installer, fixture.supervisor, service, health);
	ASSERT_TRUE(engine.start_active().has_value());
	fixture.supervisor->terminate_current();
	EXPECT_FALSE(engine.watchdog(std::chrono::steady_clock::now()).has_value());
	EXPECT_TRUE(engine.running());
	EXPECT_EQ(fixture.supervisor->started().size(), 2u);

	DeploymentEngine rebooted(fixture.installer, std::make_shared<FakeSupervisor>(), service, health);
	EXPECT_TRUE(rebooted.start_active().has_value());
	EXPECT_TRUE(rebooted.running());
}

TEST(DeploymentEngineTest, InvalidHealthPortDoesNotStopAnUnconfirmedRelease)
{
	for (const auto restoring : { false, true })
	{
		SCOPED_TRACE(restoring);
		TemporaryTree tree;
		auto fixture = make_fixture(tree);
		ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
		ASSERT_TRUE(fixture.installer->install("v2", tree.stage("v2")).has_value());
		ASSERT_TRUE(fixture.installer->activate("v2", true, "candidate").has_value());
		if (restoring)
		{
			ASSERT_TRUE(fixture.installer->rollback(true).has_value());
		}
		auto record = read_record(tree);
		record["release_id"] = restoring ? "v1" : "v2";
		write_record(tree, record);

		ServiceSpec service;
		service.executable = "app.exe";
		Health::HealthCheckSpec health;
		health.kind = Health::CheckKind::Tcp;
		health.port = 127675;
		health.interval = std::chrono::milliseconds(10);
		DeploymentEngine engine(fixture.installer, fixture.supervisor, service, health);

		for (const auto& result : { engine.start_active(), engine.rollback_to(restoring ? "v1" : "v2") })
		{
			ASSERT_FALSE(result.has_value());
			EXPECT_NE(result.error().find("got 127675"), std::string::npos) << result.error();
		}
		EXPECT_TRUE(fixture.supervisor->stopped().empty()) << "설정 오류인데 서비스를 내렸다";
		EXPECT_TRUE(engine.running());

		DeploymentEngine corrected(fixture.installer, fixture.supervisor, service, Health::HealthCheckSpec{});
		EXPECT_TRUE(corrected.start_active().has_value());
		EXPECT_FALSE(fixture.installer->state()->pending_readiness);
		EXPECT_EQ(fixture.supervisor->started().size(), 1u);
	}
}

TEST(DeploymentEngineTest, LaunchExplainsAnUnavailableWorkingDirectory)
{
	for (const auto exists : { false, true })
	{
		if (exists && !deletion_is_enforced())
		{
			continue;
		}
		SCOPED_TRACE(exists);
		TemporaryTree tree;
		ServiceSpec service;
		service.working_directory = tree.path("work");
		std::error_code error;
		if (exists)
		{
			std::filesystem::create_directory(service.working_directory);
			std::filesystem::permissions(service.working_directory, std::filesystem::perms::owner_read, error);
			ASSERT_FALSE(error) << error.message();
		}
		auto fixture = make_fixture(tree, "app.exe", false, service);

		const auto applied = fixture.engine->apply("v1", tree.stage("v1"));

		ASSERT_FALSE(applied.has_value());
		EXPECT_NE(applied.error().find("service.working_directory"), std::string::npos) << applied.error();
		EXPECT_TRUE(fixture.supervisor->started().empty());
		if (exists)
		{
			std::filesystem::permissions(service.working_directory, std::filesystem::perms::owner_all, error);
		}
	}
}

TEST(DeploymentEngineTest, FirstApplyCanUseTheCurrentLinkAsItsWorkingDirectory)
{
	TemporaryTree tree;
	ServiceSpec service;
	service.working_directory = tree.path("service/current");
	auto fixture = make_fixture(tree, "app.exe", false, service);

	const auto applied = fixture.engine->apply("v1", tree.stage("v1"));
	if (!std::filesystem::is_symlink(tree.path("service/current")))
	{
		GTEST_SKIP() << "symbolic links are not available";
	}

	EXPECT_TRUE(applied.has_value()) << (applied.has_value() ? "" : applied.error());
	EXPECT_TRUE(fixture.engine->running());
}

TEST(DeploymentEngineTest, WorkingDirectoryThatOnlyTheNewReleaseHasDoesNotBlockTheSwitch)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	if (!std::filesystem::is_symlink(tree.path("service/current")))
	{
		GTEST_SKIP() << "symbolic links are not available";
	}

	ServiceSpec service;
	service.executable = "app.exe";
	service.working_directory = tree.path("service/current/app");
	DeploymentEngine engine(fixture.installer, fixture.supervisor, service, Health::HealthCheckSpec{});
	ASSERT_TRUE(engine.start_active().has_value());
	const auto source = tree.stage("v2");
	for (const auto& refused : { engine.restart(), engine.apply("v2", source) })
	{
		ASSERT_FALSE(refused.has_value());
		EXPECT_NE(refused.error().find("service.working_directory"), std::string::npos) << refused.error();
	}
	const auto absent = engine.apply("v3", tree.path("cache/v3"));
	ASSERT_FALSE(absent.has_value());
	EXPECT_NE(absent.error().find("not downloaded"), std::string::npos) << absent.error();

	tree.write("cache/v2/app/data", "x");
	service.working_directory = tree.path("service/releases/v0/app");
	DeploymentEngine pinned(fixture.installer, fixture.supervisor, service, Health::HealthCheckSpec{});
	ASSERT_TRUE(pinned.start_active().has_value());
	const auto refused = pinned.apply("v2", source);
	ASSERT_FALSE(refused.has_value());
	EXPECT_NE(refused.error().find("service.working_directory"), std::string::npos) << refused.error();
	EXPECT_TRUE(fixture.supervisor->stopped().empty()) << "전환해도 생기지 않는 작업 폴더인데 서비스를 내렸다";
	EXPECT_TRUE(engine.running());

	const auto applied = engine.apply("v2", source);

	EXPECT_TRUE(applied.has_value()) << (applied.has_value() ? "" : applied.error());
	EXPECT_TRUE(engine.running());
	EXPECT_EQ(fixture.installer->state()->active, "v2");
}

TEST(DeploymentEngineTest, WorkingDirectoryMissingFromTheTargetReleaseKeepsTheServiceRunning)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	const auto first = tree.stage("v1");
	const auto second = tree.stage("v2");
	ASSERT_TRUE(fixture.engine->apply("v1", first).has_value());
	if (!std::filesystem::is_symlink(tree.path("service/current")))
	{
		GTEST_SKIP() << "symbolic links are not available";
	}
	tree.write("service/releases/v1/work/data", "written while running");
	ServiceSpec service;
	service.executable = "app.exe";
	service.working_directory = tree.path("service/current/work");
	DeploymentEngine engine(fixture.installer, fixture.supervisor, service, Health::HealthCheckSpec{});
	ASSERT_TRUE(engine.start_active().has_value());

	const auto applied = engine.apply("v2", second);

	ASSERT_FALSE(applied.has_value());
	EXPECT_NE(applied.error().find("service.working_directory"), std::string::npos) << applied.error();
	EXPECT_NE(applied.error().find(second), std::string::npos) << applied.error();
	EXPECT_TRUE(fixture.supervisor->stopped().empty()) << "전환할 판에 작업 폴더가 없는데 서비스를 내렸다";

	tree.write("cache/v2/work/data", "x");
	ASSERT_TRUE(engine.apply("v2", second).has_value());
	tree.write("cache/v3/work/data", "x");
	ASSERT_TRUE(engine.apply("v3", tree.stage("v3")).has_value());
	const auto stopped = fixture.supervisor->stopped();

	EXPECT_FALSE(engine.apply("v1", first).has_value());
	EXPECT_EQ(fixture.supervisor->stopped(), stopped) << "새로 설치할 파일에 작업 폴더가 없는데 서비스를 내렸다";

	std::filesystem::remove_all(tree.path("service/releases/v1/work"));

	EXPECT_FALSE(engine.rollback_to("v1").has_value());
	EXPECT_EQ(fixture.supervisor->stopped(), stopped) << "복귀할 판에 작업 폴더가 없는데 서비스를 내렸다";

	std::filesystem::remove_all(tree.path("cache/v2/work"));
	const auto reused = engine.apply("v2", second);

	EXPECT_TRUE(reused.has_value()) << (reused.has_value() ? "" : reused.error());
	EXPECT_EQ(fixture.installer->state()->active, "v2");
}

TEST(DeploymentEngineTest, ExecutableMissingFromTheReleaseKeepsTheServiceRunning)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	const auto first = tree.stage("v1");
	ASSERT_TRUE(fixture.engine->apply("v1", first).has_value());
	ServiceSpec service;
	service.executable = "renamed.exe";
	Health::HealthCheckSpec health;
	health.interval = std::chrono::milliseconds(10);
	DeploymentEngine engine(fixture.installer, fixture.supervisor, service, health);
	ASSERT_TRUE(engine.start_active().has_value());

	const auto restarted = engine.restart();

	ASSERT_FALSE(restarted.has_value());
	EXPECT_NE(restarted.error().find("service.executable"), std::string::npos) << restarted.error();
	EXPECT_NE(restarted.error().find(fixture.installer->release_directory("v1")), std::string::npos) << restarted.error();
	EXPECT_TRUE(fixture.supervisor->stopped().empty()) << "현재 판에 실행 파일이 없는데 서비스를 내렸다";
	EXPECT_TRUE(engine.running());

	ASSERT_TRUE(engine.apply("v2", tree.stage("v2", "renamed.exe")).has_value());
	const auto stopped = fixture.supervisor->stopped();

	for (const auto& result : { engine.rollback_to("v1"), engine.apply("v1", first), engine.apply("v3", tree.stage("v3")) })
	{
		ASSERT_FALSE(result.has_value());
		EXPECT_NE(result.error().find("service.executable"), std::string::npos) << result.error();
	}
	EXPECT_EQ(fixture.supervisor->stopped(), stopped) << "기동할 판에 실행 파일이 없는데 서비스를 내렸다";
	EXPECT_TRUE(engine.running());
	EXPECT_EQ(fixture.installer->state()->active, "v2");
	EXPECT_TRUE(engine.restart().has_value());
}

TEST(DeploymentEngineTest, StoppedServiceIsRestoredWhenTheRollbackTargetLacksTheExecutable)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	ServiceSpec service;
	service.executable = "renamed.exe";
	Health::HealthCheckSpec health;
	health.interval = std::chrono::milliseconds(10);
	DeploymentEngine engine(fixture.installer, fixture.supervisor, service, health);
	ASSERT_TRUE(engine.start_active().has_value());
	ASSERT_TRUE(engine.apply("v2", tree.stage("v2", "renamed.exe")).has_value());
	fixture.supervisor->terminate_current();

	const auto reverted = engine.rollback_to("v1");

	ASSERT_FALSE(reverted.has_value());
	EXPECT_NE(reverted.error().find("rolled back to 'v2' and confirmed readiness"), std::string::npos) << reverted.error();
	EXPECT_TRUE(engine.running());
	EXPECT_EQ(fixture.installer->state()->active, "v2");
}

TEST(DeploymentEngineTest, RestartIsRefusedWhenTheCurrentLinkCannotReachTheWorkingDirectory)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	tree.write("cache/v1/work/data", "x");
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	const auto link = tree.path("service/current");
	if (!std::filesystem::is_symlink(link))
	{
		GTEST_SKIP() << "symbolic links are not available";
	}
	ServiceSpec service;
	service.executable = "app.exe";
	service.working_directory = tree.path("service/current/work");
	DeploymentEngine engine(fixture.installer, fixture.supervisor, service, Health::HealthCheckSpec{});
	ASSERT_TRUE(engine.start_active().has_value());
	ASSERT_TRUE(std::filesystem::remove(link));
	std::filesystem::create_directory_symlink("releases/absent", link);

	const auto restarted = engine.restart();

	ASSERT_FALSE(restarted.has_value());
	EXPECT_NE(restarted.error().find("service.working_directory"), std::string::npos) << restarted.error();
	EXPECT_TRUE(fixture.supervisor->stopped().empty()) << "기동에 쓸 작업 폴더가 없는데 서비스를 내렸다";
	EXPECT_TRUE(engine.running());
}

TEST(DeploymentEngineTest, ReadyRecoveredReleaseIsConfirmedBeforeTheNextSwitch)
{
	TemporaryTree tree;
	const auto blocked = tree.path("service/state.json.tmp");
	bool blocking = true;
	ServiceSpec service;
	service.on_stage = [&](std::string_view stage, const std::string&)
	{
		if (blocking && stage == "restore")
		{
			EXPECT_TRUE(std::filesystem::create_directory(blocked));
		}
	};
	auto fixture = make_fixture(tree, "app.exe", false, service);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	fixture.supervisor->exit_on_next_start();
	ASSERT_FALSE(fixture.engine->apply("v2", tree.stage("v2")).has_value());
	ASSERT_TRUE(fixture.engine->running());
	ASSERT_TRUE(fixture.installer->state()->restoring);
	blocking = false;

	const auto stopped = fixture.supervisor->stopped();
	const auto refused = fixture.engine->apply("v3", tree.stage("v3"));
	ASSERT_FALSE(refused.has_value());
	EXPECT_NE(refused.error().find("cannot persist readiness of 'v1'"), std::string::npos) << refused.error();
	EXPECT_EQ(fixture.supervisor->stopped(), stopped);

	ASSERT_TRUE(std::filesystem::remove(blocked));
	fixture.supervisor->exit_on_next_start();
	const auto failed = fixture.engine->apply("v3", tree.stage("v3"));
	ASSERT_FALSE(failed.has_value());
	EXPECT_NE(failed.error().find("rolled back to 'v1' and confirmed readiness"), std::string::npos) << failed.error();
	EXPECT_TRUE(fixture.engine->running());
	EXPECT_EQ(fixture.installer->state()->active, "v1");
	EXPECT_FALSE(fixture.installer->state()->pending_readiness);
}

TEST(DeploymentEngineTest, RecoveredReleaseThatIsDownIsStartedBeforeTheNextSwitch)
{
	for (const auto exits_later : { false, true })
	{
		SCOPED_TRACE(exits_later);
		TemporaryTree tree;
		const auto blocked = tree.path("service/state.json.tmp");
		std::shared_ptr<FakeSupervisor> supervisor;
		bool recovering = true;
		ServiceSpec service;
		service.on_stage = [&](std::string_view stage, const std::string&)
		{
			if (recovering && stage == "restore")
			{
				exits_later ? static_cast<void>(std::filesystem::create_directory(blocked)) : supervisor->fail_next_start();
			}
			else if (!recovering && stage == "activate")
			{
				supervisor->exit_on_next_start();
			}
		};
		auto fixture = make_fixture(tree, "app.exe", false, service);
		supervisor = fixture.supervisor;
		ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
		supervisor->exit_on_next_start();
		ASSERT_FALSE(fixture.engine->apply("v2", tree.stage("v2")).has_value());
		if (exits_later)
		{
			ASSERT_TRUE(std::filesystem::remove(blocked));
			supervisor->terminate_current();
		}
		ASSERT_FALSE(fixture.engine->running());
		ASSERT_TRUE(fixture.installer->state()->restoring);
		recovering = false;

		const auto failed = fixture.engine->apply("v3", tree.stage("v3"));

		ASSERT_FALSE(failed.has_value());
		EXPECT_NE(failed.error().find("rolled back to 'v1' and confirmed readiness"), std::string::npos) << failed.error();
		EXPECT_TRUE(fixture.engine->running());
		EXPECT_EQ(fixture.installer->state()->active, "v1");
		EXPECT_FALSE(fixture.installer->state()->pending_readiness);
	}
}

TEST(DeploymentEngineTest, RollbackToARecoveredReleaseThatIsDownStartsItOnce)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	ASSERT_TRUE(fixture.installer->install("v2", tree.stage("v2")).has_value());
	ASSERT_TRUE(fixture.installer->activate("v2", true, "candidate").has_value());
	ASSERT_TRUE(fixture.installer->rollback(true).has_value());
	fixture.supervisor->terminate_current();

	const auto restored = fixture.engine->rollback_to("v1");

	EXPECT_TRUE(restored.has_value()) << (restored.has_value() ? "" : restored.error());
	EXPECT_TRUE(fixture.engine->running());
	EXPECT_EQ(fixture.supervisor->started().size(), 2u);
	EXPECT_FALSE(fixture.installer->state()->pending_readiness);
}

TEST(DeploymentEngineTest, UnreadyRecoveredReleaseDoesNotBecomeTheRollbackTarget)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	ASSERT_TRUE(fixture.installer->install("v2", tree.stage("v2")).has_value());
	ASSERT_TRUE(fixture.installer->activate("v2", true, "candidate").has_value());
	ASSERT_TRUE(fixture.installer->rollback(true).has_value());
	ASSERT_TRUE(fixture.installer->state()->restoring);

	ServiceSpec service;
	service.executable = "app.exe";
	Health::HealthCheckSpec health;
	health.kind = Health::CheckKind::Tcp;
	health.port = 1;
	health.interval = std::chrono::milliseconds(10);
	DeploymentEngine engine(fixture.installer, fixture.supervisor, service, health);

	const auto applied = engine.apply("v3", tree.stage("v3"));
	ASSERT_FALSE(applied.has_value());
	EXPECT_NE(applied.error().find("no rollback target"), std::string::npos) << applied.error();
	EXPECT_TRUE(fixture.installer->state()->previous.empty());
}

TEST(DeploymentEngineTest, ResumeStopsDescendantsBeforeStartingTheReleaseAgain)
{
	for (const auto stop_fails : { false, true })
	{
		SCOPED_TRACE(stop_fails);
		TemporaryTree tree;
		auto first = make_fixture(tree);
		ASSERT_TRUE(first.engine->apply("v1", tree.stage("v1")).has_value());

		auto resumed = make_fixture(tree);
		resumed.supervisor->already_running(1, 1001);
		resumed.supervisor->leave_descendants();
		if (stop_fails)
		{
			resumed.supervisor->fail_stop();
		}
		EXPECT_EQ(resumed.engine->start_active().has_value(), !stop_fails);
		EXPECT_EQ(resumed.supervisor->stopped(), std::vector<int64_t>{ 1 });
		EXPECT_EQ(resumed.supervisor->started().size(), stop_fails ? 0u : 1u);
		EXPECT_EQ(resumed.engine->running(), !stop_fails);
		EXPECT_EQ(read_record(tree).at("release_id").as_string(), "v1");
	}
}

TEST(DeploymentEngineTest, ResumeFinishesAnInterruptedStopInsteadOfAdoptingTheDyingInstance)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	boost::json::object interrupted;
	fixture.supervisor->on_stop([&](void) { interrupted = read_record(tree); });
	ASSERT_TRUE(fixture.engine->restart().has_value());
	ASSERT_EQ(interrupted.at("process_id").as_int64(), 1);
	ASSERT_NE(read_record(tree), interrupted);

	write_record(tree, interrupted);
	auto resumed = make_fixture(tree);
	resumed.supervisor->already_running(1, 1001);
	ASSERT_TRUE(resumed.engine->start_active().has_value());
	EXPECT_EQ(resumed.supervisor->stopped(), std::vector<int64_t>{ 1 });
	EXPECT_EQ(resumed.supervisor->started().size(), 1u);
	EXPECT_TRUE(resumed.engine->running());
	EXPECT_EQ(read_record(tree).at("process_id").as_int64(), 2);
}

TEST(DeploymentEngineTest, FailedStopLeavesTheInstanceAdoptable)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	fixture.supervisor->fail_stop();
	ASSERT_FALSE(fixture.engine->restart().has_value());

	auto resumed = make_fixture(tree);
	resumed.supervisor->already_running(1, 1001);
	ASSERT_TRUE(resumed.engine->start_active().has_value());
	EXPECT_TRUE(resumed.supervisor->stopped().empty());
	EXPECT_TRUE(resumed.supervisor->started().empty());
	EXPECT_TRUE(resumed.engine->running());
}

TEST(DeploymentEngineTest, StopRecordFailureKeepsTheActiveServiceRunning)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	const auto original = read_record(tree);
	const auto blocked = tree.path("service/runtime.json.tmp");
	ASSERT_TRUE(std::filesystem::create_directory(blocked));
	EXPECT_FALSE(fixture.engine->apply("v2", tree.stage("v2")).has_value());
	EXPECT_TRUE(fixture.engine->running());
	EXPECT_TRUE(fixture.supervisor->stopped().empty());
	EXPECT_EQ(fixture.supervisor->started().size(), 1u);
	EXPECT_EQ(fixture.installer->state()->active, "v1");
	ASSERT_TRUE(std::filesystem::exists(record_path(tree)));
	EXPECT_EQ(read_record(tree), original);
	ASSERT_TRUE(std::filesystem::remove(blocked));
	EXPECT_TRUE(fixture.engine->apply("v2", tree.stage("v2")).has_value());
	EXPECT_EQ(fixture.installer->state()->active, "v2");
}

TEST(DeploymentEngineTest, StopRejectsAnUnverifiedRecordWithoutOverwritingIt)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	const auto original = read_record(tree);
	auto changed = original;
	changed["start_token"] = 77;
	write_record(tree, changed);
	EXPECT_FALSE(fixture.engine->stop().has_value());
	EXPECT_TRUE(fixture.engine->running());
	EXPECT_TRUE(fixture.supervisor->stopped().empty());
	ASSERT_TRUE(std::filesystem::exists(record_path(tree)));
	EXPECT_EQ(read_record(tree), changed);
	write_record(tree, original);
	EXPECT_TRUE(fixture.engine->stop().has_value());
}

TEST(DeploymentEngineTest, StopReportsFailureToUndoTheStoppingMarker)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	fixture.supervisor->on_stop([&](void) { std::filesystem::create_directory(tree.path("service/runtime.json.tmp")); });
	fixture.supervisor->fail_stop();
	auto result = fixture.engine->stop();
	ASSERT_FALSE(result.has_value());
	EXPECT_TRUE(result.error().contains("stop refused"));
	EXPECT_TRUE(result.error().contains("runtime.json"));
	EXPECT_TRUE(fixture.engine->running());
}

TEST(DeploymentEngineTest, StopRestoresTheMissingRecordWhenTheVerifiedInstanceCannotStop)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	const auto original = read_record(tree);
	std::filesystem::remove(record_path(tree));
	fixture.supervisor->fail_stop();
	EXPECT_FALSE(fixture.engine->stop().has_value());
	ASSERT_TRUE(std::filesystem::exists(record_path(tree)));
	EXPECT_EQ(read_record(tree), original);
	auto resumed = make_fixture(tree);
	resumed.supervisor->already_running(1, 1001);
	EXPECT_TRUE(resumed.engine->start_active().has_value());
	EXPECT_TRUE(resumed.supervisor->started().empty());
}

TEST(DeploymentEngineTest, StopRetryPreservesAnInterruptedStopOnFailure)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	auto interrupted = read_record(tree);
	interrupted["stopping"] = true;
	write_record(tree, interrupted);
	auto resumed = make_fixture(tree);
	resumed.supervisor->already_running(1, 1001);
	resumed.supervisor->fail_stop();
	EXPECT_FALSE(resumed.engine->start_active().has_value());
	EXPECT_EQ(read_record(tree), interrupted);
	EXPECT_FALSE(resumed.engine->start_active().has_value());
	EXPECT_EQ(resumed.supervisor->stopped().size(), 2u);
	EXPECT_TRUE(resumed.supervisor->started().empty());
}

#ifndef _WIN32
TEST(DeploymentEngineTest, StopRecordSyncFailureDoesNotLeaveAStopRequest)
{
	if (!deletion_is_enforced())
	{
		GTEST_SKIP() << "this filesystem does not enforce directory permissions";
	}
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ASSERT_TRUE(fixture.engine->apply("v1", tree.stage("v1")).has_value());
	const auto original = read_record(tree);
	std::filesystem::permissions(tree.service_root(), std::filesystem::perms::owner_write | std::filesystem::perms::owner_exec);
	auto stopped = fixture.engine->stop();
	std::filesystem::permissions(tree.service_root(), std::filesystem::perms::owner_all);
	ASSERT_FALSE(stopped.has_value());
	EXPECT_TRUE(stopped.error().contains("sync directory"));
	EXPECT_TRUE(fixture.engine->running());
	EXPECT_TRUE(fixture.supervisor->stopped().empty());
	EXPECT_EQ(read_record(tree), original);
}
#endif

TEST(DeploymentEngineTest, ReadinessIntervalCannotExtendStartupTimeout)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ServiceSpec service;
	service.executable = "app.exe";
	service.startup_timeout = std::chrono::seconds(1);
	Health::HealthCheckSpec health;
	health.success_threshold = 2;
	health.interval = std::chrono::seconds(4);
	DeploymentEngine engine(fixture.installer, fixture.supervisor, service, health);
	const auto started = std::chrono::steady_clock::now();
	auto result = engine.apply("v1", tree.stage("v1"));
	const auto elapsed = std::chrono::steady_clock::now() - started;
	ASSERT_FALSE(result.has_value());
	EXPECT_TRUE(result.error().contains("readiness not confirmed"));
	EXPECT_LT(elapsed, std::chrono::seconds(3));
	EXPECT_FALSE(engine.running());
}

TEST(DeploymentEngineTest, LateHttpSuccessCannotConfirmReadiness)
{
	TemporaryTree tree;
	auto fixture = make_fixture(tree);
	ServiceSpec service;
	service.executable = "app.exe";
	service.startup_timeout = std::chrono::seconds(1);
	TestSupport::LoopbackListener listener;
	Health::HealthCheckSpec health;
	health.kind = Health::CheckKind::Http;
	health.port = listener.port();
	health.timeout = std::chrono::seconds(5);
	DeploymentEngine engine(fixture.installer, fixture.supervisor, service, health);
	bool received = false;
	std::thread server(
		[&](void)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
			while (std::chrono::steady_clock::now() < deadline)
			{
				const auto client = listener.next();
				if (client != TestSupport::kInvalidSocket)
				{
					char buffer[1024]{};
					received = ::recv(client, buffer, sizeof(buffer), 0) > 0;
					std::this_thread::sleep_for(std::chrono::seconds(3));
					TestSupport::send_response(client, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
					TestSupport::close_socket(client);
					return;
				}
			}
		});
	const auto started = std::chrono::steady_clock::now();
	auto result = engine.apply("v1", tree.stage("v1"));
	const auto elapsed = std::chrono::steady_clock::now() - started;
	server.join();
	ASSERT_TRUE(received);
	EXPECT_FALSE(result.has_value());
	EXPECT_LT(elapsed, std::chrono::milliseconds(2500));
	EXPECT_FALSE(engine.running());
}

#ifndef _WIN32
TEST(DeploymentEngineTest, RestartedAgentReplacesAServiceWhoseMainProcessDied)
{
	TemporaryTree tree;
	const auto source = tree.stage("v1", "app.sh");
	tree.write("cache/v1/app.sh", "#!/bin/sh\n/bin/sleep 30 &\necho $! > child.pid\n: > ready\nwait\n");
	Install::InstallOptions install_options;
	install_options.service_root = tree.service_root();
	auto installer = std::make_shared<Install::ReleaseInstaller>(install_options);
	ServiceSpec service;
	service.executable = "app.sh";
	service.stop_timeout = std::chrono::seconds(2);
	DeploymentEngine first(installer, std::make_shared<Process::NativeProcessSupervisor>(), service, Health::HealthCheckSpec{});
	ASSERT_TRUE(first.apply("v1", source).has_value());
	ASSERT_TRUE(tree.wait_for("service/releases/v1/ready", std::chrono::seconds(5)));
	const auto leader = static_cast<pid_t>(read_record(tree).at("process_id").as_int64());
	const auto child = static_cast<pid_t>(std::stoll(tree.read("service/releases/v1/child.pid")));
	ASSERT_EQ(::kill(leader, SIGKILL), 0);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (first.running() && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	ASSERT_EQ(::kill(child, 0), 0);

	DeploymentEngine resumed(installer, std::make_shared<Process::NativeProcessSupervisor>(), service, Health::HealthCheckSpec{});
	const auto started = resumed.start_active();

	EXPECT_TRUE(started.has_value()) << (started.has_value() ? "" : started.error());
	EXPECT_TRUE(resumed.running());
	EXPECT_EQ(::kill(child, 0), -1);
	EXPECT_EQ(errno, ESRCH);
	EXPECT_TRUE(resumed.stop().has_value());
	EXPECT_TRUE(first.stop().has_value());
}
#endif
