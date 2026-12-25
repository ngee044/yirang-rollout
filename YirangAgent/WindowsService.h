#pragma once

#include <atomic>
#include <chrono>
#include <functional>

namespace YirangAgent
{
	auto run_windows_service(std::function<int(void)> run, std::atomic<bool>& stop) -> int;
	auto service_progress(std::chrono::milliseconds wait = {}) -> void;
	auto service_ready(void) -> void;
}
