#include "WindowsService.h"

#include <windows.h>

#include <mutex>
#include <utility>

namespace YirangAgent
{
	namespace
	{
		wchar_t name[] = L"YirangAgent";
		SERVICE_STATUS_HANDLE service = nullptr;
		std::mutex status_mutex;
		std::atomic<bool>* stopping = nullptr;
		std::function<int(void)> entry;
		int exit_code = 1;

		auto report_status(DWORD state, DWORD result = ERROR_SUCCESS) -> bool
		{
			SERVICE_STATUS status{};
			status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
			status.dwCurrentState = state;
			status.dwWin32ExitCode = result;
			if (state == SERVICE_RUNNING)
			{
				status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
			}
			if (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING)
			{
				status.dwWaitHint = 120000;
				status.dwCheckPoint = 1;
			}
			return SetServiceStatus(service, &status) != FALSE;
		}

		auto WINAPI control(DWORD operation, DWORD, void*, void*) -> DWORD
		{
			if (operation == SERVICE_CONTROL_INTERROGATE)
			{
				return NO_ERROR;
			}
			if (operation != SERVICE_CONTROL_STOP && operation != SERVICE_CONTROL_SHUTDOWN)
			{
				return ERROR_CALL_NOT_IMPLEMENTED;
			}
			std::scoped_lock guard(status_mutex);
			if (service && !stopping->exchange(true))
			{
				report_status(SERVICE_STOP_PENDING);
			}
			return NO_ERROR;
		}

		auto WINAPI service_main(DWORD, wchar_t**) -> void
		{
			service = RegisterServiceCtrlHandlerExW(name, control, nullptr);
			if (!service)
			{
				return;
			}
			if (report_status(SERVICE_START_PENDING))
			{
				exit_code = entry();
			}
			std::scoped_lock guard(status_mutex);
			report_status(SERVICE_STOPPED, exit_code == 0 ? ERROR_SUCCESS : ERROR_SERVICE_NOT_ACTIVE);
			service = nullptr;
		}
	}

	auto run_windows_service(std::function<int(void)> run, std::atomic<bool>& stop) -> int
	{
		entry = std::move(run);
		stopping = &stop;
		SERVICE_TABLE_ENTRYW services[] = { { name, service_main }, { nullptr, nullptr } };
		if (!StartServiceCtrlDispatcherW(services))
		{
			return 1;
		}
		return exit_code;
	}

	auto service_ready(void) -> void
	{
		std::scoped_lock guard(status_mutex);
		if (service && !stopping->load() && !report_status(SERVICE_RUNNING))
		{
			stopping->store(true);
		}
	}
}
