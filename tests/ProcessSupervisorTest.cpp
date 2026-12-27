#include <gtest/gtest.h>

#include "TemporaryDirectory.h"

#include "PosixProcessSupervisor.h"
#include "PosixSystemControl.h"
#include "ProcessIdentity.h"

#include <chrono>
#include <cerrno>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include <unistd.h>
#include <sys/wait.h>

using namespace Process;

namespace
{
	constexpr auto kShell = "/bin/sh";

	struct ProcessGroupGuard
	{
		pid_t id;

		~ProcessGroupGuard(void)
		{
			::kill(-id, SIGKILL);
			int wait_status = 0;
			::waitpid(id, &wait_status, 0);
		}
	};

	auto wait_until_finished(IProcessSupervisor& supervisor, const ProcessHandle& handle, std::chrono::seconds timeout) -> ProcessStatus
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;

		ProcessStatus last{ ProcessState::Unknown, std::nullopt, std::nullopt };
		while (std::chrono::steady_clock::now() < deadline)
		{
			auto current = supervisor.status(handle);
			if (!current)
			{
				return last;
			}

			last = current.value();
			if (last.state != ProcessState::Running)
			{
				return last;
			}

			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}

		return last;
	}

	using TestSupport::TemporaryDirectory;
}

TEST(SystemControlTest, RebootIsScheduledOnlyWhenTheShutdownProgramAcceptsIt)
{
	const TemporaryDirectory tree;
	const auto request = [&tree](const std::string& body, std::chrono::milliseconds timeout = std::chrono::seconds(30))
	{
		const auto program = tree.write("shutdown", "#!/bin/sh\n" + body + "\n");
		std::filesystem::permissions(program, std::filesystem::perms::owner_all);
		return schedule_reboot(program, timeout);
	};

	const auto accepted = request("echo \"$@\" > '" + tree.path("arguments") + "'");
	EXPECT_TRUE(accepted.has_value()) << (accepted.has_value() ? "" : accepted.error());
	EXPECT_EQ(tree.read("arguments"), "-r +1\n");
	EXPECT_TRUE(request("sleep 2; exit 3", std::chrono::milliseconds(100)).has_value()) << "예약 시각까지 실행을 유지하는 shutdown 도 접수로 판정해야 한다";

	const auto refused = request("exit 3");
	ASSERT_FALSE(refused.has_value());
	EXPECT_TRUE(refused.error().ends_with("exit code 3")) << refused.error();
	const auto terminated = request("kill -TERM $$");
	ASSERT_FALSE(terminated.has_value());
	EXPECT_TRUE(terminated.error().contains("terminated by signal 15")) << terminated.error();
	EXPECT_FALSE(schedule_reboot(tree.path("absent"), std::chrono::seconds(1)).has_value());
}

TEST(ProcessSupervisorTest, StartsAndStopsProcess)
{
	PosixProcessSupervisor supervisor;

	const auto handle = supervisor.start({ kShell, { "-c", "sleep 30" }, "", {} });
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());

	const auto running = supervisor.status(handle.value());
	ASSERT_TRUE(running.has_value());
	EXPECT_EQ(running.value().state, ProcessState::Running);

	const auto stopped = supervisor.stop(handle.value(), std::chrono::seconds(2));
	ASSERT_TRUE(stopped.has_value()) << (stopped.has_value() ? "" : stopped.error());

	const auto final_status = supervisor.status(handle.value());
	ASSERT_TRUE(final_status.has_value());
	EXPECT_NE(final_status.value().state, ProcessState::Running);
}

TEST(ProcessSupervisorTest, ReportsExitCode)
{
	PosixProcessSupervisor supervisor;

	const auto handle = supervisor.start({ kShell, { "-c", "exit 7" }, "", {} });
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());

	const auto status = wait_until_finished(supervisor, handle.value(), std::chrono::seconds(5));

	EXPECT_EQ(status.state, ProcessState::Exited);
	ASSERT_TRUE(status.exit_code.has_value());
	EXPECT_EQ(status.exit_code.value(), 7);
}

TEST(ProcessSupervisorTest, MissingExecutableFailsToStart)
{
	PosixProcessSupervisor supervisor;

	const auto handle = supervisor.start({ "/nonexistent/yirang-should-not-exist", {}, "", {} });

	ASSERT_FALSE(handle.has_value());
	EXPECT_NE(handle.error().find("yirang-should-not-exist"), std::string::npos);
}

TEST(ProcessSupervisorTest, ForcesTerminationWhenGracefulIsIgnored)
{
	PosixProcessSupervisor supervisor;
	const TemporaryDirectory directory;

	const auto handle = supervisor.start({ kShell, { "-c", "trap '' TERM; : > ready; while :; do sleep 0.2; done" }, directory.path(), {} });
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());
	ASSERT_TRUE(directory.wait_for("ready", std::chrono::seconds(5)));

	const auto stopped = supervisor.stop(handle.value(), std::chrono::seconds(1));
	ASSERT_TRUE(stopped.has_value()) << (stopped.has_value() ? "" : stopped.error());

	const auto status = supervisor.status(handle.value());
	ASSERT_TRUE(status.has_value());
	EXPECT_EQ(status.value().state, ProcessState::Signaled);
	ASSERT_TRUE(status.value().signal.has_value());
	EXPECT_EQ(status.value().signal.value(), SIGKILL);
}

TEST(ProcessSupervisorTest, StopsStubbornDescendantsAfterTheLeaderExitsOnTerm)
{
	PosixProcessSupervisor supervisor;
	const TemporaryDirectory directory;
	const auto command = "trap 'exit 0' TERM; /bin/sh -c 'trap \"\" TERM; echo $$ > child.pid; : > child.ready; while :; do sleep 0.1; done' & wait";

	const auto handle = supervisor.start({ kShell, { "-c", command }, directory.path(), {} });
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());
	const ProcessGroupGuard guard{ static_cast<pid_t>(handle.value().id) };
	ASSERT_TRUE(directory.wait_for("child.ready", std::chrono::seconds(5)));
	const auto child = static_cast<pid_t>(std::stoll(directory.read("child.pid")));
	ASSERT_EQ(::kill(child, 0), 0);

	const auto stopped = supervisor.stop(handle.value(), std::chrono::seconds(1));
	ASSERT_TRUE(stopped.has_value()) << (stopped.has_value() ? "" : stopped.error());
	EXPECT_EQ(::kill(child, 0), -1);
	EXPECT_EQ(errno, ESRCH);
}

TEST(ProcessSupervisorTest, StopsStubbornDescendantsWhenTheLeaderAlreadyExited)
{
	PosixProcessSupervisor supervisor;
	const TemporaryDirectory directory;
	const auto command = "/bin/sh -c 'trap \"\" TERM; echo $$ > child.pid; : > child.ready; while :; do sleep 0.1; done' & "
						 "until [ -f child.ready ]; do sleep 0.01; done; exit 0";

	const auto handle = supervisor.start({ kShell, { "-c", command }, directory.path(), {} });
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());
	const ProcessGroupGuard guard{ static_cast<pid_t>(handle.value().id) };
	ASSERT_TRUE(directory.wait_for("child.ready", std::chrono::seconds(5)));
	ASSERT_EQ(wait_until_finished(supervisor, handle.value(), std::chrono::seconds(5)).state, ProcessState::Exited);
	const auto child = static_cast<pid_t>(std::stoll(directory.read("child.pid")));
	ASSERT_EQ(::kill(child, 0), 0);

	PosixProcessSupervisor successor;
	const auto adopted = successor.adopt(*handle);
	ASSERT_FALSE(adopted.has_value());
	EXPECT_EQ(adopted.error(), kRecordedDescendantsLeft);

	const auto stopped = supervisor.stop(handle.value(), std::chrono::seconds(1));
	ASSERT_TRUE(stopped.has_value()) << (stopped.has_value() ? "" : stopped.error());
	EXPECT_EQ(::kill(child, 0), -1);
	EXPECT_EQ(errno, ESRCH);
}

TEST(ProcessSupervisorTest, StopRefusesADifferentStartToken)
{
	PosixProcessSupervisor supervisor;
	const auto handle = supervisor.start({ kShell, { "-c", "sleep 30" }, "", {} });
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());
	const ProcessGroupGuard guard{ static_cast<pid_t>(handle.value().id) };
	ASSERT_NE(handle.value().start_token, 0u);

	const auto stopped = supervisor.stop(ProcessHandle{ handle.value().id, handle.value().start_token + 1 }, std::chrono::seconds(1));
	ASSERT_FALSE(stopped.has_value());
	EXPECT_NE(stopped.error().find("not the recorded instance"), std::string::npos);
	const auto status = supervisor.status(handle.value());
	ASSERT_TRUE(status.has_value());
	EXPECT_EQ(status.value().state, ProcessState::Running);
	EXPECT_TRUE(supervisor.stop(handle.value(), std::chrono::seconds(1)).has_value());
}

TEST(ProcessSupervisorTest, StopRejectsProcessIdOne)
{
	PosixProcessSupervisor supervisor;
	const auto stopped = supervisor.stop(ProcessHandle{ 1 }, std::chrono::seconds(1));
	ASSERT_FALSE(stopped.has_value());
	EXPECT_EQ(stopped.error(), "invalid process handle");
}

TEST(ProcessSupervisorTest, AppliesWorkingDirectory)
{
	PosixProcessSupervisor supervisor;
	const TemporaryDirectory directory;

	const auto handle = supervisor.start({ kShell, { "-c", "pwd > pwd.txt" }, directory.path(), {} });
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());

	const auto status = wait_until_finished(supervisor, handle.value(), std::chrono::seconds(5));
	ASSERT_EQ(status.state, ProcessState::Exited);

	const auto recorded = directory.read("pwd.txt");
	EXPECT_NE(recorded.find(directory.root().filename().string()), std::string::npos);
}

TEST(ProcessSupervisorTest, AppliesEnvironmentOverrides)
{
	PosixProcessSupervisor supervisor;
	const TemporaryDirectory directory;

	const auto handle = supervisor.start({ kShell, { "-c", "printf '%s' \"$YIRANG_RELEASE_ID\" > env.txt" }, directory.path(), { { "YIRANG_RELEASE_ID", "rel_230" } } });
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());

	const auto status = wait_until_finished(supervisor, handle.value(), std::chrono::seconds(5));
	ASSERT_EQ(status.state, ProcessState::Exited);

	EXPECT_EQ(directory.read("env.txt"), "rel_230");
}

TEST(ProcessSupervisorTest, StartFillsTheStartToken)
{
	PosixProcessSupervisor supervisor;

	const auto handle = supervisor.start({ kShell, { "-c", "sleep 30" }, "", {} });
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());

	EXPECT_NE(handle.value().start_token, 0u);

	auto queried = start_token(handle.value().id);
	ASSERT_TRUE(queried.has_value()) << (queried.has_value() ? "" : queried.error());
	EXPECT_EQ(queried.value(), handle.value().start_token);

	EXPECT_TRUE(supervisor.stop(handle.value(), std::chrono::seconds(2)).has_value());
}

TEST(ProcessSupervisorTest, AdoptRefusesADifferentStartToken)
{
	PosixProcessSupervisor owner;

	const auto handle = owner.start({ kShell, { "-c", "sleep 30" }, "", {} });
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());

	PosixProcessSupervisor successor;
	const auto refused = successor.adopt(ProcessHandle{ handle.value().id, handle.value().start_token + 1 });

	ASSERT_FALSE(refused.has_value());
	EXPECT_NE(refused.error().find("not the recorded instance"), std::string::npos) << refused.error();

	const auto untouched = owner.status(handle.value());
	ASSERT_TRUE(untouched.has_value());
	EXPECT_EQ(untouched.value().state, ProcessState::Running);

	EXPECT_TRUE(owner.stop(handle.value(), std::chrono::seconds(2)).has_value());
}

TEST(ProcessSupervisorTest, AdoptRefusesAHandleWithoutAStartToken)
{
	PosixProcessSupervisor owner;

	const auto handle = owner.start({ kShell, { "-c", "sleep 30" }, "", {} });
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());

	PosixProcessSupervisor successor;
	const auto refused = successor.adopt(ProcessHandle{ handle.value().id, 0 });

	ASSERT_FALSE(refused.has_value());
	EXPECT_NE(refused.error().find("no start token"), std::string::npos) << refused.error();

	EXPECT_TRUE(owner.stop(handle.value(), std::chrono::seconds(2)).has_value());
}

TEST(ProcessSupervisorTest, AdoptRefusesAProcessThatIsGone)
{
	PosixProcessSupervisor owner;

	const auto handle = owner.start({ kShell, { "-c", "exit 0" }, "", {} });
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());

	const auto finished = wait_until_finished(owner, handle.value(), std::chrono::seconds(5));
	ASSERT_EQ(finished.state, ProcessState::Exited);

	PosixProcessSupervisor successor;
	const auto refused = successor.adopt(handle.value());

	ASSERT_FALSE(refused.has_value());
}

TEST(ProcessSupervisorTest, AdoptedProcessIsReportedRunningAndCanBeStopped)
{
	PosixProcessSupervisor owner;
	const TemporaryDirectory directory;

	const auto handle = owner.start({ kShell, { "-c", "trap '' TERM; : > ready; while :; do sleep 0.2; done" }, directory.path(), {} });
	ASSERT_TRUE(handle.has_value()) << (handle.has_value() ? "" : handle.error());
	ASSERT_TRUE(directory.wait_for("ready", std::chrono::seconds(5)));

	PosixProcessSupervisor successor;
	const auto taken = successor.adopt(handle.value());
	ASSERT_TRUE(taken.has_value()) << (taken.has_value() ? "" : taken.error());

	const auto running = successor.status(taken.value());
	ASSERT_TRUE(running.has_value());
	EXPECT_EQ(running.value().state, ProcessState::Running);

	const auto stopped = successor.stop(taken.value(), std::chrono::seconds(1));
	ASSERT_TRUE(stopped.has_value()) << (stopped.has_value() ? "" : stopped.error());

	const auto after = successor.status(taken.value());
	ASSERT_TRUE(after.has_value());
	EXPECT_NE(after.value().state, ProcessState::Running);
}

TEST(ProcessSupervisorTest, AdoptsAndStopsAProcessItDidNotStart)
{
	const TemporaryDirectory directory;

	int channel[2] = { -1, -1 };
	ASSERT_EQ(::pipe(channel), 0);

	const auto command = "cd '" + directory.path() + "' && trap '' TERM; : > ready; while :; do sleep 0.2; done";

	const pid_t intermediate = ::fork();
	ASSERT_GE(intermediate, 0);

	if (intermediate == 0)
	{
		const pid_t forked = ::fork();
		if (forked == 0)
		{
			::setsid();
			::execl(kShell, "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
			::_exit(127);
		}

		const auto written = ::write(channel[1], &forked, sizeof(forked));
		::_exit(forked > 0 && written == sizeof(forked) ? 0 : 1);
	}

	::close(channel[1]);

	pid_t orphan = -1;
	const auto received = ::read(channel[0], &orphan, sizeof(orphan));
	::close(channel[0]);

	int reaped = 0;
	ASSERT_EQ(::waitpid(intermediate, &reaped, 0), intermediate);
	ASSERT_EQ(received, static_cast<ssize_t>(sizeof(orphan)));
	ASSERT_GT(orphan, 0);

	struct OrphanGuard
	{
		pid_t id;
		~OrphanGuard() { ::kill(-id, SIGKILL); }
	} guard{ orphan };

	ASSERT_TRUE(directory.wait_for("ready", std::chrono::seconds(5)));

	auto token = start_token(static_cast<int64_t>(orphan));
	ASSERT_TRUE(token.has_value()) << (token.has_value() ? "" : token.error());

	PosixProcessSupervisor successor;
	const auto taken = successor.adopt(ProcessHandle{ static_cast<int64_t>(orphan), token.value() });
	ASSERT_TRUE(taken.has_value()) << (taken.has_value() ? "" : taken.error());

	const auto running = successor.status(taken.value());
	ASSERT_TRUE(running.has_value()) << (running.has_value() ? "" : running.error());
	EXPECT_EQ(running.value().state, ProcessState::Running);

	const auto stopped = successor.stop(taken.value(), std::chrono::seconds(1));
	ASSERT_TRUE(stopped.has_value()) << (stopped.has_value() ? "" : stopped.error());

	const auto after = successor.status(taken.value());
	ASSERT_TRUE(after.has_value());
	EXPECT_EQ(after.value().state, ProcessState::Exited);
}

TEST(ProcessIdentityTest, RejectsANonPositiveProcessId)
{
	const auto zero = start_token(0);
	ASSERT_FALSE(zero.has_value());
	EXPECT_EQ(zero.error(), "invalid process id");

	const auto negative = start_token(-1);
	ASSERT_FALSE(negative.has_value());
	EXPECT_EQ(negative.error(), "invalid process id");
}

TEST(ProcessIdentityTest, ReturnsAStableTokenForTheCallingProcess)
{
	const auto first = start_token(static_cast<int64_t>(::getpid()));
	ASSERT_TRUE(first.has_value()) << (first.has_value() ? "" : first.error());
	EXPECT_NE(first.value(), 0u);

	const auto second = start_token(static_cast<int64_t>(::getpid()));
	ASSERT_TRUE(second.has_value());
	EXPECT_EQ(first.value(), second.value());
}

TEST(ProcessIdentityTest, BootIdentityIsPresentAndStable)
{
	const auto first = boot_identity();
	ASSERT_TRUE(first.has_value()) << (first.has_value() ? "" : first.error());
	EXPECT_FALSE(first.value().empty());

	const auto second = boot_identity();
	ASSERT_TRUE(second.has_value());
	EXPECT_EQ(first.value(), second.value());
}

TEST(ProcessSupervisorTest, RejectsLaunchBeforeExecutableCanRun)
{
	TestSupport::TemporaryDirectory directory;
	PosixProcessSupervisor supervisor;
	ProcessStartOptions options{ kShell, { "-c", "echo started > started.txt" }, directory.path(), {} };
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
		supervisor.stop(*result, std::chrono::seconds(1));
	}
	ASSERT_FALSE(result.has_value());
	EXPECT_TRUE(prepared);
	EXPECT_EQ(result.error(), "record unavailable");
	EXPECT_FALSE(std::filesystem::exists(directory.path("started.txt")));
}
