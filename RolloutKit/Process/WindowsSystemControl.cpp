#include "WindowsSystemControl.h"
#include "WindowsHandle.h"

#include <reason.h>

namespace Process
{
	auto WindowsSystemControl::request_reboot(void) -> std::expected<void, std::string>
	{
		HANDLE raw_token = nullptr;
		if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &raw_token))
		{
			return std::unexpected(windows_error("OpenProcessToken"));
		}
		WindowsHandle token(raw_token);
		TOKEN_PRIVILEGES privilege{};
		privilege.PrivilegeCount = 1;
		privilege.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
		if (!LookupPrivilegeValueW(nullptr, L"SeShutdownPrivilege", &privilege.Privileges[0].Luid))
		{
			return std::unexpected(windows_error("LookupPrivilegeValueW"));
		}
		TOKEN_PRIVILEGES previous{};
		DWORD size = sizeof(previous);
		if (!AdjustTokenPrivileges(token.get(), FALSE, &privilege, size, &previous, &size) || GetLastError() != ERROR_SUCCESS)
		{
			return std::unexpected("rebooting requires the shutdown privilege");
		}
		const auto accepted = InitiateSystemShutdownExW(nullptr, nullptr, kRebootDelayMinutes * 60, FALSE, TRUE,
														SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_MAINTENANCE | SHTDN_REASON_FLAG_PLANNED);
		const auto error = GetLastError();
		AdjustTokenPrivileges(token.get(), FALSE, &previous, 0, nullptr, nullptr);
		if (!accepted)
		{
			return std::unexpected(windows_error("InitiateSystemShutdownExW", error));
		}
		return {};
	}
}
