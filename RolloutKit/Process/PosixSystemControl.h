#pragma once

#include "ISystemControl.h"

#include <chrono>

namespace Process
{
	auto schedule_reboot(const std::string& program, std::chrono::milliseconds timeout) -> std::expected<void, std::string>;

	class PosixSystemControl : public ISystemControl
	{
	public:
		auto request_reboot(void) -> std::expected<void, std::string> override;
	};
}
