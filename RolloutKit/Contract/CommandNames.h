#pragma once

#include <array>
#include <string_view>

namespace Contract
{
	namespace Commands
	{
		inline constexpr auto kDownloadVersion = "download_version";
		inline constexpr auto kApplyVersion = "apply_version";
		inline constexpr auto kCurrentStatus = "current_status";
		inline constexpr auto kCleanOldVersion = "clean_old_version";
		inline constexpr auto kRollbackVersion = "rollback_version";
		inline constexpr auto kUpdateConfiguration = "update_configuration";
		inline constexpr auto kRestartService = "restart_service";
		inline constexpr auto kRebootDevice = "reboot_device";
		inline constexpr std::array<std::string_view, 8> kAll{ kDownloadVersion, kApplyVersion,		   kCurrentStatus,	kCleanOldVersion,
															   kRollbackVersion, kUpdateConfiguration, kRestartService, kRebootDevice };
		inline constexpr std::array<std::string_view, 2> kDestructive{ kCleanOldVersion, kRebootDevice };
	}

}
