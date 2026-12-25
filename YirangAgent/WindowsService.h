#pragma once

#include <atomic>
#include <functional>

namespace YirangAgent
{
	auto run_windows_service(std::function<int(void)> run, std::atomic<bool>& stop) -> int;
	auto service_ready(void) -> void;
}
