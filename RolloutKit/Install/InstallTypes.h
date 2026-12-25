#pragma once

#include <cstdint>
#include <string>

namespace Install
{
	struct InstallOptions
	{
		std::string service_root;

		int keep_previous_releases{ 2 };
		bool require_verified_download{ false };
	};

	struct ActivationState
	{
		std::string active;
		std::string previous;

		std::string updated_at;
		bool pending_readiness{ false };
		std::string recovery;
		std::string request_id;
		bool replacing_active{ false };
		bool restoring{ false };
	};
}
