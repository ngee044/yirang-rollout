#include <gtest/gtest.h>

#include "ProcessIdentity.h"
#include "TemporaryDirectory.h"
#include "WindowsFixture.h"
#include "WindowsProcessSupervisor.h"

#include <chrono>
#include <thread>

using namespace Process;
using namespace std::chrono_literals;

namespace
{
	auto wait_for_exit(WindowsProcessSupervisor& supervisor, const ProcessHandle& handle) -> std::optional<int32_t>
	{
		const auto deadline = std::chrono::steady_clock::now() + 10s;
		while (std::chrono::steady_clock::now() < deadline)
		{
			const auto status = supervisor.status(handle);
			if (!status)
			{
				break;
			}
			if (status->state == ProcessState::Exited)
			{
				return status->exit_code;
			}
			std::this_thread::sleep_for(20ms);
		}
		return std::nullopt;
	}

	struct StopGuard
	{
		WindowsProcessSupervisor& supervisor;
		ProcessHandle handle;
		~StopGuard(void) { (void)supervisor.stop(handle, 0s); }
	};
}

TEST(ProcessSupervisorTest, StartsAndStopsProcess)
{
	WindowsProcessSupervisor supervisor;
	const auto handle = supervisor.start({ TestSupport::fixture_path(), { "wait" }, "", {} });
	ASSERT_TRUE(handle.has_value()) << handle.error();
	StopGuard guard{ supervisor, *handle };
	ASSERT_EQ(supervisor.status(*handle)->state, ProcessState::Running);
	ASSERT_EQ(start_token(handle->id).value_or(0), handle->start_token);
	EXPECT_NE(handle->start_token, 0u);
	auto stopped = supervisor.stop(*handle, 1s);
	ASSERT_TRUE(stopped.has_value()) << stopped.error();
	EXPECT_EQ(supervisor.status(*handle)->state, ProcessState::Exited);
	EXPECT_TRUE(supervisor.stop(*handle, 0s).has_value());
}

TEST(ProcessSupervisorTest, ReportsExitCode)
{
	WindowsProcessSupervisor supervisor;
	const auto handle = supervisor.start({ TestSupport::fixture_path(), { "exit" }, "", {} });
	ASSERT_TRUE(handle.has_value()) << handle.error();
	StopGuard guard{ supervisor, *handle };
	EXPECT_EQ(wait_for_exit(supervisor, *handle), 37);
	EXPECT_FALSE(supervisor.adopt(*handle).has_value());
}

TEST(ProcessSupervisorTest, RejectsMissingExecutableAndInvalidParameters)
{
	WindowsProcessSupervisor supervisor;
	EXPECT_FALSE(supervisor.start({ "missing-yirang-binary.exe", {}, "", {} }).has_value());
	EXPECT_FALSE(supervisor.start({ TestSupport::fixture_path(), { std::string("a\0b", 3) }, "", {} }).has_value());
	EXPECT_FALSE(supervisor.start({ TestSupport::fixture_path(), {}, "", { { "bad=key", "invalid" } } }).has_value());
	EXPECT_FALSE(supervisor.stop({ 1, 1 }, 0s).has_value());
}

TEST(ProcessSupervisorTest, PreservesArgumentsEnvironmentAndWorkingDirectory)
{
	TestSupport::TemporaryDirectory directory;
	const auto binary = directory.path("app with spaces.exe");
	std::filesystem::copy_file(TestSupport::fixture_path(), binary);
	WindowsProcessSupervisor supervisor;
	const auto handle = supervisor.start({ binary,
										   { "record", "매장 1", "", "path with spaces", "quote\"here", "slash\\", "a\\\"b" },
										   directory.path(),
										   { { "YIRANG_UNICODE", "단말" }, { "Yirang_Fixture_Value", "before" }, { "YIRANG_FIXTURE_VALUE", "after" } } });
	ASSERT_TRUE(handle.has_value()) << handle.error();
	StopGuard guard{ supervisor, *handle };
	ASSERT_EQ(wait_for_exit(supervisor, *handle), 0);
	EXPECT_EQ(directory.read("args.txt"), "\npath with spaces\nquote\"here\nslash\\\na\\\"b\nafter");
}

TEST(ProcessSupervisorTest, StopsStubbornDescendantsEvenIfLeaderHasExited)
{
	for (const std::string mode : { "tree", "orphan" })
	{
		SCOPED_TRACE(mode);
		TestSupport::TemporaryDirectory directory;
		WindowsProcessSupervisor supervisor;
		const auto handle = supervisor.start({ TestSupport::fixture_path(), { mode }, directory.path(), {} });
		ASSERT_TRUE(handle.has_value()) << handle.error();
		StopGuard guard{ supervisor, *handle };
		ASSERT_TRUE(directory.wait_for("started.txt", 10s));
		ASSERT_TRUE(directory.wait_for("child.txt", 2s));
		const auto child_id = static_cast<DWORD>(std::stoul(directory.read("child.txt")));
		WindowsHandle child(OpenProcess(SYNCHRONIZE, FALSE, child_id));
		ASSERT_TRUE(child);
		ASSERT_EQ(WaitForSingleObject(child.get(), 0), WAIT_TIMEOUT);
		if (mode == "orphan")
		{
			ASSERT_EQ(wait_for_exit(supervisor, *handle), 0);
		}
		const auto stopped = supervisor.stop(*handle, 0s);
		ASSERT_TRUE(stopped.has_value()) << stopped.error();
		EXPECT_EQ(supervisor.status(*handle)->state, ProcessState::Exited);
		EXPECT_EQ(WaitForSingleObject(child.get(), 2000), WAIT_OBJECT_0);
	}
}

TEST(ProcessSupervisorTest, RefusesForgedTokenAndUnrelatedProcess)
{
	WindowsProcessSupervisor supervisor;
	const auto handle = supervisor.start({ TestSupport::fixture_path(), { "wait" }, "", {} });
	ASSERT_TRUE(handle.has_value()) << handle.error();
	StopGuard guard{ supervisor, *handle };
	ProcessHandle invalid{ handle->id, handle->start_token + 1 };
	EXPECT_FALSE(supervisor.status(invalid).has_value());
	EXPECT_FALSE(supervisor.stop(invalid, 0s).has_value());
	EXPECT_FALSE(supervisor.adopt(invalid).has_value());
	EXPECT_FALSE(supervisor.adopt({ handle->id, 0 }).has_value());
	const auto self = GetCurrentProcessId();
	EXPECT_FALSE(supervisor.adopt({ self, start_token(self).value_or(0) }).has_value());
	EXPECT_EQ(supervisor.status(*handle)->state, ProcessState::Running);
}

TEST(ProcessSupervisorTest, AdoptsAfterOriginalSupervisorReleasesHandles)
{
	ProcessHandle saved;
	{
		WindowsProcessSupervisor owner;
		auto handle = owner.start({ TestSupport::fixture_path(), { "wait" }, "", {} });
		ASSERT_TRUE(handle.has_value()) << handle.error();
		saved = *handle;
	}
	WindowsProcessSupervisor resumed;
	auto adopted = resumed.adopt(saved);
	ASSERT_TRUE(adopted.has_value()) << adopted.error();
	StopGuard guard{ resumed, *adopted };
	WindowsHandle process(OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(adopted->id)));
	ASSERT_TRUE(process);
	EXPECT_EQ(resumed.status(*adopted)->state, ProcessState::Running);
	const auto stopped = resumed.stop(*adopted, 0s);
	ASSERT_TRUE(stopped.has_value()) << stopped.error();
	EXPECT_EQ(WaitForSingleObject(process.get(), 0), WAIT_OBJECT_0);
	EXPECT_EQ(resumed.status(*adopted)->state, ProcessState::Exited);
}

TEST(ProcessIdentityTest, BootIdentityAndStartTokenArePresentAndStable)
{
	auto first = boot_identity();
	ASSERT_TRUE(first.has_value()) << first.error();
	EXPECT_FALSE(first->empty());
	EXPECT_EQ(*first, boot_identity().value_or(""));
	EXPECT_FALSE(start_token(-1).has_value());
	auto token = start_token(GetCurrentProcessId());
	ASSERT_TRUE(token.has_value()) << token.error();
	EXPECT_NE(*token, 0u);
	EXPECT_EQ(*token, start_token(GetCurrentProcessId()).value_or(0));
}

TEST(ProcessSupervisorTest, RejectsLaunchBeforeExecutableCanRun)
{
	TestSupport::TemporaryDirectory directory;
	WindowsProcessSupervisor supervisor;
	ProcessStartOptions options{ TestSupport::fixture_path(), { "mark" }, directory.path(), {} };
	bool prepared = false;
	options.before_exec = [&](const ProcessHandle& child) -> std::expected<void, std::string>
	{
		prepared = child.id > 1 && child.start_token && start_token(child.id).value_or(0) == child.start_token;
		EXPECT_FALSE(std::filesystem::exists(directory.path("started.txt")));
		return std::unexpected("record unavailable");
	};
	auto result = supervisor.start(options);
	if (result)
	{
		EXPECT_TRUE(supervisor.stop(*result, std::chrono::seconds(1)).has_value());
	}
	ASSERT_FALSE(result.has_value());
	EXPECT_TRUE(prepared);
	EXPECT_EQ(result.error(), "record unavailable");
	EXPECT_FALSE(std::filesystem::exists(directory.path("started.txt")));
}
