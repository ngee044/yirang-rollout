#pragma once

#include <windows.h>

#include <format>
#include <memory>
#include <string>

namespace Process
{
	struct CloseWindowsHandle
	{
		auto operator()(HANDLE value) const noexcept -> void { CloseHandle(value); }
	};
	using WindowsHandle = std::unique_ptr<void, CloseWindowsHandle>;

	inline auto windows_error(const char* action, DWORD code = GetLastError()) -> std::string { return std::format("{} failed (Windows error {})", action, code); }
}
