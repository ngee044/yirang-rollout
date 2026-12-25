#pragma once

#include <windows.h>

#include <filesystem>
#include <string>

namespace TestSupport
{
	inline auto fixture_path(void) -> std::string
	{
		std::wstring executable(32768, L'\0');
		executable.resize(GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size())));
		return (std::filesystem::path(executable).parent_path() / "ProcessFixture.exe").string();
	}
}
