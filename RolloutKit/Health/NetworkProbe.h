#pragma once

#include "HealthTypes.h"
#include "IHealthProbe.h"

#include <chrono>

namespace Health
{
	class NetworkProbe : public IHealthProbe
	{
	public:
		explicit NetworkProbe(const HealthCheckSpec& spec, std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max());

		static auto validate(const HealthCheckSpec& spec) -> std::expected<void, std::string>;

		auto probe(void) -> std::expected<void, std::string> override;

	private:
		auto probe_tcp(long timeout_ms) -> std::expected<void, std::string>;
		auto probe_http(long timeout_ms) -> std::expected<void, std::string>;

		HealthCheckSpec spec_;
		std::chrono::steady_clock::time_point deadline_;
	};
}
