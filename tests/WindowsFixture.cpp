#include "WindowsFixture.h"

#include <cstdlib>
#include <fstream>
#include <string_view>

namespace
{
	auto CALLBACK ignore_break(DWORD) -> BOOL { return TRUE; }
}

auto main(int argc, char* argv[]) -> int
{
	const std::string_view mode = argc > 1 ? argv[1] : "";
	if (mode == "exit")
	{
		return 37;
	}
	if (mode == "record")
	{
		wchar_t unicode_value[32]{};
		if (!std::wstring_view(GetCommandLineW()).contains(L"매장 1") || !GetEnvironmentVariableW(L"YIRANG_UNICODE", unicode_value, 32)
			|| std::wstring_view(unicode_value) != L"단말")
		{
			return 3;
		}
		std::ofstream file("args.txt", std::ios::binary);
		for (int i = 3; i < argc; ++i)
		{
			file << argv[i] << '\n';
		}
		if (const auto* value = std::getenv("YIRANG_FIXTURE_VALUE"))
		{
			file << value;
		}
		return file.good() ? 0 : 1;
	}
	if (mode == "tree" || mode == "orphan")
	{
		const auto file = TestSupport::fixture_path();
		auto command = "\"" + file + "\" stubborn";
		STARTUPINFOA startup{};
		startup.cb = sizeof(startup);
		PROCESS_INFORMATION child{};
		if (!CreateProcessA(file.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &child))
		{
			return 2;
		}
		CloseHandle(child.hThread);
		CloseHandle(child.hProcess);
		std::ofstream pid("child.tmp");
		pid << child.dwProcessId;
		pid.close();
		if (!pid || !MoveFileExW(L"child.tmp", L"child.txt", MOVEFILE_WRITE_THROUGH))
		{
			return 4;
		}
		if (mode == "orphan")
		{
			return 0;
		}
	}
	if (mode == "stubborn")
	{
		SetConsoleCtrlHandler(ignore_break, TRUE);
	}
	if (mode == "mark" || mode == "stubborn")
	{
		std::ofstream("started.txt") << "ready";
	}
	Sleep(30000);
	return 0;
}
