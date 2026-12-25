#include "ProcessIdentity.h"
#include "WindowsHandle.h"

#include <limits>

namespace Process
{
	namespace
	{
		auto timestamp(FILETIME value) -> uint64_t { return static_cast<uint64_t>(value.dwHighDateTime) << 32 | value.dwLowDateTime; }
	}

	auto start_token(int64_t id) -> std::expected<uint64_t, std::string>
	{
		if (id <= 0 || id > std::numeric_limits<DWORD>::max())
		{
			return std::unexpected("invalid process id");
		}
		WindowsHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(id)));
		if (!process)
		{
			return std::unexpected(windows_error("OpenProcess"));
		}
		FILETIME created{}, exited{}, kernel{}, user{};
		if (!GetProcessTimes(process.get(), &created, &exited, &kernel, &user))
		{
			return std::unexpected(windows_error("GetProcessTimes"));
		}
		return timestamp(created);
	}

	auto boot_identity(void) -> std::expected<std::string, std::string>
	{
		HKEY key = nullptr;
		const auto opened
			= RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\YirangRollout\\Boot", 0, nullptr, REG_OPTION_VOLATILE, KEY_QUERY_VALUE, nullptr, &key, nullptr);
		if (opened != ERROR_SUCCESS)
		{
			return std::unexpected(windows_error("RegCreateKeyExW", opened));
		}
		FILETIME created{};
		const auto queried = RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &created);
		RegCloseKey(key);
		if (queried != ERROR_SUCCESS)
		{
			return std::unexpected(windows_error("RegQueryInfoKeyW", queried));
		}
		return std::to_string(timestamp(created));
	}
}
