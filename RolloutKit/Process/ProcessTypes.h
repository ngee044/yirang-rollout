#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Process
{
	inline constexpr auto kRecordedProcessGone = "process is gone or is not the recorded instance";
	inline constexpr auto kRecordedDescendantsLeft = "the recorded process group still has descendants";

	struct ProcessHandle
	{
		int64_t id{ 0 };

		uint64_t start_token{ 0 };
	};

	enum class ProcessState : uint8_t
	{
		Running,
		Exited,
		Signaled,
		Unknown
	};

	struct ProcessStatus
	{
		ProcessState state{ ProcessState::Unknown };

		std::optional<int32_t> exit_code;

		std::optional<int32_t> signal;
	};

	struct ProcessStartOptions
	{
		std::string executable_path;
		std::vector<std::string> arguments;

		std::string working_directory;

		std::vector<std::pair<std::string, std::string>> environment;
		std::vector<std::string> unset_environment{};
		std::function<std::expected<void, std::string>(const ProcessHandle&)> before_exec{};
	};
}
