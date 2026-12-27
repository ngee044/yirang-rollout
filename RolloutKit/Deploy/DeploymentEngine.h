#pragma once

#include "DeployTypes.h"

#include "HealthTypes.h"
#include "IHealthProbe.h"
#include "IProcessSupervisor.h"
#include "ReleaseInstaller.h"

#include <deque>
#include <expected>
#include <memory>
#include <optional>
#include <string>

namespace Deploy
{
	class DeploymentEngine
	{
	public:
		DeploymentEngine(std::shared_ptr<Install::ReleaseInstaller> installer,
						 std::shared_ptr<Process::IProcessSupervisor> supervisor,
						 const ServiceSpec& service,
						 const Health::HealthCheckSpec& health);

		auto apply(const std::string& release_id, const std::string& source_directory, const std::string& request_id = {}) -> std::expected<void, std::string>;

		auto rollback_to(const std::string& release_id, const std::string& request_id = {}) -> std::expected<void, std::string>;

		auto confirm_redelivery(const std::string& release_id, const std::string& request_id) -> std::expected<void, std::string>;

		auto start_active(void) -> std::expected<void, std::string>;

		auto restart(void) -> std::expected<void, std::string>;

		auto active_release_directory(void) const -> std::expected<std::string, std::string>;

		auto stop(void) -> std::expected<void, std::string>;

		auto running(void) -> bool;
		auto watchdog(std::chrono::steady_clock::time_point now) -> std::expected<std::string, std::string>;

		auto last_detail(void) const -> std::string;

	private:
		auto switch_release(const std::string& release_id, const std::optional<std::string>& source, const std::string& request_id) -> std::expected<void, std::string>;
		auto validate_service_executable(void) const -> std::expected<void, std::string>;
		auto validate_working_directory(const std::string& release_root = {}) const -> std::expected<void, std::string>;
		auto validate_before_stop(const std::string& release_root, bool switches_release) -> std::expected<void, std::string>;
		auto launch(const std::string& release_id) -> std::expected<void, std::string>;
		auto complete_activation(const std::string& release_id, bool restoring = false) -> std::expected<void, std::string>;
		auto await_ready(void) -> std::expected<void, std::string>;
		auto make_probe(std::chrono::steady_clock::time_point deadline) -> std::shared_ptr<Health::IHealthProbe>;

		auto restore_previous(void) -> std::expected<std::string, std::string>;
		auto recover(const std::string& reason) -> std::expected<void, std::string>;

		auto resume(const std::string& release_id) -> std::expected<void, std::string>;

		auto record_path(void) const -> std::string;
		auto record(void) -> std::expected<RuntimeRecord, std::string>;
		auto unreadable_record(const std::string& reason) -> std::expected<RuntimeRecord, std::string>;
		auto write_record(const RuntimeRecord& next) const -> std::expected<void, std::string>;
		auto clear_record(void) const -> std::expected<void, std::string>;
		auto process_handle(void) const -> Process::ProcessHandle;
		auto checked_record(void) -> std::expected<RuntimeRecord, std::string>;

		std::shared_ptr<Install::ReleaseInstaller> installer_;
		std::shared_ptr<Process::IProcessSupervisor> supervisor_;

		ServiceSpec service_;
		Health::HealthCheckSpec health_;

		std::optional<RuntimeRecord> instance_;

		std::string last_detail_;
		std::deque<std::chrono::steady_clock::time_point> restarts_;
		bool restart_pending_{ false };
		bool watchdog_reverted_{ false };
	};
}
