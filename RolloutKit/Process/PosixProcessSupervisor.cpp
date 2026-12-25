#include "PosixProcessSupervisor.h"

#include "PosixExec.h"

#include "ProcessIdentity.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <format>
#include <thread>

#include <fcntl.h>
#include <limits>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <crt_externs.h>
#define YIRANG_ENVIRON (*_NSGetEnviron())
#else
extern char** environ;
#define YIRANG_ENVIRON environ
#endif

namespace Process
{
	namespace
	{
		constexpr auto kPollInterval = std::chrono::milliseconds(20);

		auto process_group_exists(int64_t id) -> std::expected<bool, std::string>
		{
			if (::kill(-static_cast<pid_t>(id), 0) == 0 || errno == EPERM)
			{
				return true;
			}

			if (errno == ESRCH)
			{
				return false;
			}

			return std::unexpected(std::format("cannot query process group {}: {}", id, std::strerror(errno)));
		}

		auto signal_process_group(const ProcessHandle& handle, int signal) -> std::expected<void, std::string>
		{
			auto token = start_token(handle.id);
			if (!token && (::kill(static_cast<pid_t>(handle.id), 0) == 0 || errno != ESRCH))
			{
				return std::unexpected(token.error());
			}
			if (token && (!handle.start_token || token.value() != handle.start_token))
			{
				return std::unexpected(std::format("process {} is not the recorded instance", handle.id));
			}

			if (::kill(-static_cast<pid_t>(handle.id), signal) != 0 && errno != ESRCH)
			{
				return std::unexpected(std::format("cannot send signal {} to process group {}: {}", signal, handle.id, std::strerror(errno)));
			}

			return {};
		}

		auto build_arguments(const ProcessStartOptions& options, std::vector<std::string>& storage) -> std::vector<char*>
		{
			storage.clear();
			storage.push_back(options.executable_path);
			for (const auto& argument : options.arguments)
			{
				storage.push_back(argument);
			}

			std::vector<char*> pointers;
			pointers.reserve(storage.size() + 1);
			for (auto& value : storage)
			{
				pointers.push_back(value.data());
			}
			pointers.push_back(nullptr);

			return pointers;
		}

		auto build_environment(const ProcessStartOptions& options, std::vector<std::string>& storage) -> std::vector<char*>
		{
			storage.clear();

			for (char** entry = YIRANG_ENVIRON; entry != nullptr && *entry != nullptr; ++entry)
			{
				const std::string line(*entry);
				const auto separator = line.find('=');
				const std::string name = (separator == std::string::npos) ? line : line.substr(0, separator);

				const auto overridden = std::find_if(options.environment.begin(), options.environment.end(), [&name](const auto& pair) { return pair.first == name; });
				if (overridden == options.environment.end()
					&& std::find(options.unset_environment.begin(), options.unset_environment.end(), name) == options.unset_environment.end())
				{
					storage.push_back(line);
				}
			}

			for (const auto& [name, value] : options.environment)
			{
				storage.push_back(std::format("{}={}", name, value));
			}

			std::vector<char*> pointers;
			pointers.reserve(storage.size() + 1);
			for (auto& value : storage)
			{
				pointers.push_back(value.data());
			}
			pointers.push_back(nullptr);

			return pointers;
		}

		auto to_status(int wait_status) -> ProcessStatus
		{
			ProcessStatus status;

			if (WIFEXITED(wait_status))
			{
				status.state = ProcessState::Exited;
				status.exit_code = WEXITSTATUS(wait_status);
				return status;
			}

			if (WIFSIGNALED(wait_status))
			{
				status.state = ProcessState::Signaled;
				status.signal = WTERMSIG(wait_status);
				return status;
			}

			status.state = ProcessState::Unknown;
			return status;
		}
	}

	auto PosixProcessSupervisor::start(const ProcessStartOptions& options) -> std::expected<ProcessHandle, std::string>
	{
		if (options.executable_path.empty())
		{
			return std::unexpected("executable_path is required");
		}

		std::vector<std::string> argument_storage;
		std::vector<std::string> environment_storage;
		auto argument_pointers = build_arguments(options, argument_storage);
		auto environment_pointers = build_environment(options, environment_storage);

		int report[2] = { -1, -1 };
		if (::socketpair(AF_UNIX, SOCK_STREAM, 0, report) != 0)
		{
			return std::unexpected(std::format("cannot create process startup channel: {}", std::strerror(errno)));
		}

		if (::fcntl(report[0], F_SETFD, FD_CLOEXEC) != 0 || ::fcntl(report[1], F_SETFD, FD_CLOEXEC) != 0)
		{
			::close(report[0]);
			::close(report[1]);

			return std::unexpected(std::format("cannot set FD_CLOEXEC on process startup channel: {}", std::strerror(errno)));
		}

		const std::string working_directory = options.working_directory;

		const pid_t child = ::fork();
		if (child < 0)
		{
			const auto reason = std::format("cannot fork: {}", std::strerror(errno));
			::close(report[0]);
			::close(report[1]);

			return std::unexpected(reason);
		}

		if (child == 0)
		{
			::close(report[0]);

			char proceed{};
			ssize_t received;
			do
			{
				received = ::read(report[1], &proceed, 1);
			} while (received < 0 && errno == EINTR);
			if (received != 1 || proceed != 1)
			{
				::_exit(127);
			}

			if (::setpgid(0, 0) != 0)
			{
				report_exec_failure(report[1]);
			}

			if (!working_directory.empty() && ::chdir(working_directory.c_str()) != 0)
			{
				report_exec_failure(report[1]);
			}

			::execve(argument_pointers[0], argument_pointers.data(), environment_pointers.data());

			report_exec_failure(report[1]);
		}

		::close(report[1]);

		const auto cancel = [&](const std::string& reason) -> std::expected<ProcessHandle, std::string>
		{
			::close(report[0]);
			while (::waitpid(child, nullptr, 0) < 0 && errno == EINTR)
			{
			}
			return std::unexpected(reason);
		};
		auto token = start_token(child);
		if (!token || !*token)
		{
			return cancel(token ? "empty process start token" : token.error());
		}
		ProcessHandle handle{ child, *token };
		if (options.before_exec)
		{
			auto recorded = options.before_exec(handle);
			if (!recorded)
			{
				return cancel(recorded.error());
			}
		}

		const char proceed = 1;
		ssize_t sent;
		do
		{
			sent = ::send(report[0], &proceed, 1, MSG_NOSIGNAL);
		} while (sent < 0 && errno == EINTR);
		if (sent != 1)
		{
			return cancel(std::format("cannot release process startup: {}", std::strerror(errno)));
		}
		int child_errno = 0;
		size_t received = 0;
		while (received < sizeof(child_errno))
		{
			auto count = ::read(report[0], reinterpret_cast<char*>(&child_errno) + received, sizeof(child_errno) - received);
			if (count == 0)
			{
				break;
			}
			if (count < 0)
			{
				if (errno == EINTR)
				{
					continue;
				}
				const auto reason = std::format("cannot read process startup status: {}", std::strerror(errno));
				::kill(child, SIGKILL);
				return cancel(reason);
			}
			received += static_cast<size_t>(count);
		}
		if (received != 0)
		{
			return cancel(
				std::format("cannot start '{}': {}", options.executable_path, received == sizeof(child_errno) ? std::strerror(child_errno) : "invalid startup report"));
		}
		::close(report[0]);

		{
			std::scoped_lock<std::mutex> guard(mutex_);
			finished_.erase(handle.id);
			adopted_.erase(handle.id);
		}

		return handle;
	}

	auto PosixProcessSupervisor::adopt(const ProcessHandle& handle) -> std::expected<ProcessHandle, std::string>
	{
		if (handle.id <= 1 || handle.id > std::numeric_limits<pid_t>::max())
		{
			return std::unexpected("invalid process handle");
		}

		if (handle.start_token == 0)
		{
			return std::unexpected(std::format("process {} has no start token to verify", handle.id));
		}

		auto token = start_token(handle.id);
		if (token && *token != handle.start_token)
		{
			return std::unexpected(kRecordedProcessGone);
		}
		if (::kill(static_cast<pid_t>(handle.id), 0) != 0)
		{
			if (errno == ESRCH)
			{
				auto group = process_group_exists(handle.id);
				if (!group)
				{
					return std::unexpected(group.error());
				}
				if (*group)
				{
					return std::unexpected("the recorded process group still has descendants");
				}
				return std::unexpected(kRecordedProcessGone);
			}
			return std::unexpected(std::format("cannot verify process {}: {}", handle.id, std::strerror(errno)));
		}
		if (!token)
		{
			return std::unexpected(token.error());
		}

		std::scoped_lock<std::mutex> guard(mutex_);
		finished_.erase(handle.id);
		adopted_.insert(handle.id);

		return handle;
	}

	auto PosixProcessSupervisor::stop(const ProcessHandle& handle, std::chrono::seconds timeout) -> std::expected<void, std::string>
	{
		if (handle.id <= 1)
		{
			return std::unexpected("invalid process handle");
		}

		auto current = status(handle);
		if (!current)
		{
			return std::unexpected(current.error());
		}

		auto group_exists = process_group_exists(handle.id);
		if (!group_exists)
		{
			return std::unexpected(group_exists.error());
		}

		if (!group_exists.value() && current.value().state != ProcessState::Running)
		{
			return {};
		}

		auto signaled = signal_process_group(handle, SIGTERM);
		if (!signaled)
		{
			return std::unexpected(signaled.error());
		}

		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (std::chrono::steady_clock::now() < deadline)
		{
			auto polled = status(handle);
			if (!polled)
			{
				return std::unexpected(polled.error());
			}

			group_exists = process_group_exists(handle.id);
			if (!group_exists)
			{
				return std::unexpected(group_exists.error());
			}

			if (!group_exists.value() && polled.value().state != ProcessState::Running)
			{
				return {};
			}

			std::this_thread::sleep_for(kPollInterval);
		}

		signaled = signal_process_group(handle, SIGKILL);
		if (!signaled)
		{
			return std::unexpected(signaled.error());
		}

		return settle(handle, timeout);
	}

	auto PosixProcessSupervisor::status(const ProcessHandle& handle) -> std::expected<ProcessStatus, std::string>
	{
		if (handle.id <= 0)
		{
			return std::unexpected("invalid process handle");
		}

		{
			std::scoped_lock<std::mutex> guard(mutex_);
			const auto cached = finished_.find(handle.id);
			if (cached != finished_.end())
			{
				return cached->second;
			}
		}

		if (adopted(handle.id))
		{
			return adopted_status(handle);
		}

		int wait_status = 0;
		const pid_t result = ::waitpid(static_cast<pid_t>(handle.id), &wait_status, WNOHANG);

		if (result == 0)
		{
			return ProcessStatus{ ProcessState::Running, std::nullopt, std::nullopt };
		}

		if (result < 0)
		{
			if (errno == ECHILD)
			{
				return ProcessStatus{ ProcessState::Unknown, std::nullopt, std::nullopt };
			}

			return std::unexpected(std::format("cannot query process {}: {}", handle.id, std::strerror(errno)));
		}

		const auto status = to_status(wait_status);

		std::scoped_lock<std::mutex> guard(mutex_);
		finished_.insert({ handle.id, status });

		return status;
	}

	auto PosixProcessSupervisor::adopted(int64_t id) -> bool
	{
		std::scoped_lock<std::mutex> guard(mutex_);

		return adopted_.contains(id);
	}

	auto PosixProcessSupervisor::adopted_status(const ProcessHandle& handle) -> std::expected<ProcessStatus, std::string>
	{
		const auto id = handle.id;

		int wait_status = 0;
		const pid_t result = ::waitpid(static_cast<pid_t>(id), &wait_status, WNOHANG);

		if (result > 0)
		{
			const auto status = to_status(wait_status);

			std::scoped_lock<std::mutex> guard(mutex_);
			finished_.insert({ id, status });
			adopted_.erase(id);

			return status;
		}

		if (result == 0)
		{
			return ProcessStatus{ ProcessState::Running, std::nullopt, std::nullopt };
		}

		if (errno != ECHILD)
		{
			return std::unexpected(std::format("cannot query process {}: {}", id, std::strerror(errno)));
		}

		if (::kill(static_cast<pid_t>(id), 0) == 0 || errno == EPERM)
		{
			auto token = start_token(id);
			if (token)
			{
				if (token.value() == handle.start_token)
				{
					return ProcessStatus{ ProcessState::Running, std::nullopt, std::nullopt };
				}
			}
			else if (::kill(static_cast<pid_t>(id), 0) == 0 || errno == EPERM)
			{
				return std::unexpected(token.error());
			}
		}
		else if (errno != ESRCH)
		{
			return std::unexpected(std::format("cannot query process {}: {}", id, std::strerror(errno)));
		}

		const ProcessStatus status{ ProcessState::Exited, std::nullopt, std::nullopt };

		std::scoped_lock<std::mutex> guard(mutex_);
		finished_.insert({ id, status });
		adopted_.erase(id);

		return status;
	}

	auto PosixProcessSupervisor::settle(const ProcessHandle& handle, std::chrono::seconds timeout) -> std::expected<void, std::string>
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		do
		{
			auto polled = status(handle);
			if (!polled)
			{
				return std::unexpected(polled.error());
			}

			auto group_exists = process_group_exists(handle.id);
			if (!group_exists)
			{
				return std::unexpected(group_exists.error());
			}

			if (!group_exists.value() && polled.value().state != ProcessState::Running)
			{
				return {};
			}

			std::this_thread::sleep_for(kPollInterval);
		} while (std::chrono::steady_clock::now() < deadline);

		return std::unexpected(std::format("process group {} is still present after SIGKILL", handle.id));
	}
}
