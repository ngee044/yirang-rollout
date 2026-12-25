#pragma once

#include "IProcessSupervisor.h"
#include "WindowsHandle.h"

#include <map>
#include <mutex>

namespace Process
{
	class WindowsProcessSupervisor final : public IProcessSupervisor
	{
	public:
		auto start(const ProcessStartOptions& options) -> std::expected<ProcessHandle, std::string> override;
		auto adopt(const ProcessHandle& handle) -> std::expected<ProcessHandle, std::string> override;
		auto stop(const ProcessHandle& handle, std::chrono::seconds timeout) -> std::expected<void, std::string> override;
		auto status(const ProcessHandle& handle) -> std::expected<ProcessStatus, std::string> override;

	private:
		struct Instance
		{
			uint64_t token;
			WindowsHandle process;
			WindowsHandle job;
		};

		auto instance(const ProcessHandle& handle) -> std::expected<Instance*, std::string>;

		std::mutex mutex_;
		std::map<int64_t, Instance> instances_;
		std::optional<std::pair<ProcessHandle, ProcessStatus>> finished_;
	};
}
