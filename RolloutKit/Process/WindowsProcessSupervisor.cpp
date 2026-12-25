#include "WindowsProcessSupervisor.h"
#include "ProcessIdentity.h"

#include <cwchar>
#include <limits>
#include <string_view>
#include <thread>
#include <vector>

namespace Process
{
	namespace
	{
		auto wide(const std::string& text) -> std::expected<std::wstring, std::string>
		{
			if (text.empty())
			{
				return std::wstring{};
			}
			if (text.contains('\0') || text.size() > 32767)
			{
				return std::unexpected("invalid process parameter");
			}
			const auto size = static_cast<int>(text.size());
			const auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, nullptr, 0);
			if (!count)
			{
				return std::unexpected(windows_error("MultiByteToWideChar"));
			}
			std::wstring result(count, L'\0');
			if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, result.data(), count) != count)
			{
				return std::unexpected(windows_error("MultiByteToWideChar"));
			}
			return result;
		}

		auto quote_argument(std::wstring_view argument) -> std::wstring
		{
			std::wstring result = L"\"";
			size_t slashes = 0;
			for (const auto ch : argument)
			{
				if (ch == L'\\')
				{
					++slashes;
					continue;
				}
				result.append(ch == L'"' ? 2 * slashes + 1 : slashes, L'\\');
				result += ch;
				slashes = 0;
			}
			result.append(2 * slashes, L'\\');
			result += L'"';
			return result;
		}

		auto environment_block(const ProcessStartOptions& options) -> std::expected<std::vector<wchar_t>, std::string>
		{
			if (options.environment.empty() && options.unset_environment.empty())
			{
				return std::vector<wchar_t>{};
			}
			const auto less
				= [](const std::wstring& lhs, const std::wstring& rhs) { return CompareStringOrdinal(lhs.c_str(), -1, rhs.c_str(), -1, TRUE) == CSTR_LESS_THAN; };
			std::map<std::wstring, std::wstring, decltype(less)> values(less);
			std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)> inherited(GetEnvironmentStringsW(), FreeEnvironmentStringsW);
			if (!inherited)
			{
				return std::unexpected(windows_error("GetEnvironmentStringsW"));
			}
			for (auto* entry = inherited.get(); *entry; entry += std::wcslen(entry) + 1)
			{
				std::wstring pair(entry);
				if (const auto equal = pair.find(L'=', 1); equal != std::wstring::npos)
				{
					values[pair.substr(0, equal)] = pair.substr(equal + 1);
				}
			}
			for (const auto& key : options.unset_environment)
			{
				auto name = wide(key);
				if (!name)
				{
					return std::unexpected(name.error());
				}
				values.erase(*name);
			}
			for (const auto& [key, value] : options.environment)
			{
				auto name = wide(key);
				auto data = wide(value);
				if (!name || !data || name->empty() || name->contains(L'='))
				{
					return std::unexpected("invalid process environment");
				}
				values[*name] = *data;
			}
			std::vector<wchar_t> block;
			for (const auto& [key, value] : values)
			{
				block.insert(block.end(), key.begin(), key.end());
				block.push_back(L'=');
				block.insert(block.end(), value.begin(), value.end());
				block.push_back(L'\0');
			}
			block.push_back(L'\0');
			return block;
		}

		auto job_name(const ProcessHandle& handle) -> std::wstring { return std::format(L"Local\\YirangRollout-{}-{}", handle.id, handle.start_token); }

		auto wait_stopped(HANDLE job, HANDLE process, std::chrono::seconds timeout) -> std::expected<bool, std::string>
		{
			const auto deadline = std::chrono::steady_clock::now() + timeout;
			for (;;)
			{
				JOBOBJECT_BASIC_ACCOUNTING_INFORMATION state{};
				if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &state, sizeof(state), nullptr))
				{
					return std::unexpected(windows_error("QueryInformationJobObject"));
				}
				if (state.ActiveProcesses == 0)
				{
					const auto result = WaitForSingleObject(process, 0);
					if (result == WAIT_OBJECT_0)
					{
						return true;
					}
					if (result != WAIT_TIMEOUT)
					{
						return std::unexpected(windows_error("WaitForSingleObject"));
					}
				}
				if (std::chrono::steady_clock::now() >= deadline)
				{
					return false;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(25));
			}
		}

		auto CALLBACK close_window(HWND window, LPARAM parameter) -> BOOL
		{
			DWORD pid = 0;
			GetWindowThreadProcessId(window, &pid);
			WindowsHandle process(OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pid));
			BOOL member = FALSE;
			if (process && IsProcessInJob(process.get(), reinterpret_cast<HANDLE>(parameter), &member) && member)
			{
				PostMessageW(window, WM_CLOSE, 0, 0);
			}
			return TRUE;
		}

		auto process_status(HANDLE process) -> std::expected<ProcessStatus, std::string>
		{
			const auto state = WaitForSingleObject(process, 0);
			if (state == WAIT_TIMEOUT)
			{
				return ProcessStatus{ ProcessState::Running, std::nullopt, std::nullopt };
			}
			DWORD code = 0;
			if (state != WAIT_OBJECT_0 || !GetExitCodeProcess(process, &code))
			{
				return std::unexpected(windows_error("process status"));
			}
			return ProcessStatus{ ProcessState::Exited, static_cast<int32_t>(code), std::nullopt };
		}
	}

	auto WindowsProcessSupervisor::start(const ProcessStartOptions& options) -> std::expected<ProcessHandle, std::string>
	{
		auto executable = wide(options.executable_path);
		auto directory = wide(options.working_directory);
		auto environment = environment_block(options);
		if (!executable || executable->empty() || !directory || !environment)
		{
			return std::unexpected(!environment ? environment.error() : "invalid executable or working directory");
		}
		std::wstring command = quote_argument(*executable);
		for (const auto& arg : options.arguments)
		{
			auto value = wide(arg);
			if (!value)
			{
				return std::unexpected(value.error());
			}
			command += L" " + quote_argument(*value);
		}
		STARTUPINFOW startup{};
		startup.cb = sizeof(startup);
		PROCESS_INFORMATION info{};
		const auto flags = CREATE_SUSPENDED | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT;
		if (!CreateProcessW(executable->c_str(), command.data(), nullptr, nullptr, FALSE, flags, environment->empty() ? nullptr : environment->data(),
							directory->empty() ? nullptr : directory->c_str(), &startup, &info))
		{
			return std::unexpected(windows_error("CreateProcessW"));
		}
		WindowsHandle process(info.hProcess);
		WindowsHandle thread(info.hThread);
		const auto cancel = [&](const std::string& reason) -> std::expected<ProcessHandle, std::string>
		{
			TerminateProcess(process.get(), 1);
			WaitForSingleObject(process.get(), 5000);
			return std::unexpected(reason);
		};
		auto token = start_token(info.dwProcessId);
		if (!token)
		{
			return cancel(token.error());
		}
		ProcessHandle handle{ info.dwProcessId, *token };
		SetLastError(ERROR_SUCCESS);
		WindowsHandle job(CreateJobObjectW(nullptr, job_name(handle).c_str()));
		if (!job || GetLastError() == ERROR_ALREADY_EXISTS)
		{
			return cancel(windows_error("CreateJobObjectW"));
		}
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
		limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
		{
			return cancel(windows_error("SetInformationJobObject"));
		}
		if (!AssignProcessToJobObject(job.get(), process.get()))
		{
			return cancel(windows_error("AssignProcessToJobObject"));
		}
		if (options.before_exec)
		{
			auto recorded = options.before_exec(handle);
			if (!recorded)
			{
				return cancel(recorded.error());
			}
		}
		if (ResumeThread(thread.get()) == static_cast<DWORD>(-1))
		{
			return cancel(windows_error("ResumeThread"));
		}
		HANDLE held = nullptr;
		if (!DuplicateHandle(GetCurrentProcess(), job.get(), process.get(), &held, JOB_OBJECT_QUERY, FALSE, 0))
		{
			const auto reason = windows_error("DuplicateHandle");
			if (WaitForSingleObject(process.get(), 0) != WAIT_OBJECT_0)
			{
				return cancel(reason);
			}
		}
		std::scoped_lock guard(mutex_);
		instances_.insert_or_assign(handle.id, Instance{ handle.start_token, std::move(process), std::move(job) });
		return handle;
	}

	auto WindowsProcessSupervisor::adopt(const ProcessHandle& handle) -> std::expected<ProcessHandle, std::string>
	{
		if (handle.id <= 1 || handle.id > std::numeric_limits<DWORD>::max() || !handle.start_token)
		{
			return std::unexpected("invalid recorded process identity");
		}
		WindowsHandle process(OpenProcess(PROCESS_QUERY_INFORMATION | SYNCHRONIZE, FALSE, static_cast<DWORD>(handle.id)));
		if (!process)
		{
			const auto reason = GetLastError();
			if (reason == ERROR_INVALID_PARAMETER)
			{
				return std::unexpected(kRecordedProcessGone);
			}
			return std::unexpected(windows_error("OpenProcess", reason));
		}
		const auto state = WaitForSingleObject(process.get(), 0);
		if (state == WAIT_OBJECT_0)
		{
			return std::unexpected(kRecordedProcessGone);
		}
		if (state != WAIT_TIMEOUT)
		{
			return std::unexpected(windows_error("WaitForSingleObject"));
		}
		auto token = start_token(handle.id);
		if (!token)
		{
			return std::unexpected(token.error());
		}
		if (*token != handle.start_token)
		{
			return std::unexpected(kRecordedProcessGone);
		}
		WindowsHandle job(OpenJobObjectW(JOB_OBJECT_QUERY | JOB_OBJECT_TERMINATE, FALSE, job_name(handle).c_str()));
		BOOL member = FALSE;
		if (!job)
		{
			return std::unexpected(windows_error("OpenJobObjectW"));
		}
		if (!IsProcessInJob(process.get(), job.get(), &member))
		{
			return std::unexpected(windows_error("IsProcessInJob"));
		}
		if (!member)
		{
			return std::unexpected("recorded process does not belong to the recorded job");
		}
		std::scoped_lock guard(mutex_);
		instances_.insert_or_assign(handle.id, Instance{ handle.start_token, std::move(process), std::move(job) });
		return handle;
	}

	auto WindowsProcessSupervisor::instance(const ProcessHandle& handle) -> std::expected<Instance*, std::string>
	{
		const auto found = instances_.find(handle.id);
		if (found == instances_.end() || !handle.start_token || found->second.token != handle.start_token)
		{
			return std::unexpected("unknown process or mismatched start token");
		}
		return &found->second;
	}

	auto WindowsProcessSupervisor::status(const ProcessHandle& handle) -> std::expected<ProcessStatus, std::string>
	{
		std::scoped_lock guard(mutex_);
		if (finished_ && handle.id == finished_->first.id && handle.start_token == finished_->first.start_token)
		{
			return finished_->second;
		}
		auto item = instance(handle);
		if (!item)
		{
			return std::unexpected(item.error());
		}
		return process_status((*item)->process.get());
	}

	auto WindowsProcessSupervisor::stop(const ProcessHandle& handle, std::chrono::seconds timeout) -> std::expected<void, std::string>
	{
		std::scoped_lock guard(mutex_);
		if (finished_ && handle.id == finished_->first.id && handle.start_token == finished_->first.start_token)
		{
			return {};
		}
		auto item = instance(handle);
		if (!item)
		{
			return std::unexpected(item.error());
		}
		const auto job = (*item)->job.get();
		const auto process = (*item)->process.get();
		EnumWindows(close_window, reinterpret_cast<LPARAM>(job));
		if (WaitForSingleObject(process, 0) == WAIT_TIMEOUT)
		{
			GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, static_cast<DWORD>(handle.id));
		}
		auto stopped = wait_stopped(job, process, timeout);
		if (!stopped)
		{
			return std::unexpected(stopped.error());
		}
		if (!*stopped)
		{
			if (!TerminateJobObject(job, 1))
			{
				return std::unexpected(windows_error("TerminateJobObject"));
			}
			stopped = wait_stopped(job, process, std::chrono::seconds(5));
			if (!stopped || !*stopped)
			{
				return std::unexpected(stopped ? "processes remain after TerminateJobObject" : stopped.error());
			}
		}
		const auto final_status = process_status(process);
		if (!final_status)
		{
			return std::unexpected(final_status.error());
		}
		finished_ = std::pair{ handle, *final_status };
		instances_.erase(handle.id);
		return {};
	}
}
