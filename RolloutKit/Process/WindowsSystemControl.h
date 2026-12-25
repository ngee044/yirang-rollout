#pragma once

#include "ISystemControl.h"

namespace Process
{
	class WindowsSystemControl final : public ISystemControl
	{
	public:
		auto request_reboot(void) -> std::expected<void, std::string> override;
	};
}
