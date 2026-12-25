#pragma once

#include "AgentMessage.h"

#include "DeploymentEngine.h"

#include "IDownloadSource.h"
#include "IMessagePublisher.h"
#include "ISystemControl.h"

#include <boost/json/object.hpp>

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace YirangAgent
{
	auto log_stage(std::string_view stage, const std::string& release_id) -> void;
	inline constexpr uint32_t kMaxTransientAttempts = 5;

	struct AgentOptions
	{
		std::string device_id;
		std::string group;

		std::string version_root;

		std::string service_root;

		std::string result_queue_url;
		std::string queue_url{};
	};

	class AgentService
	{
	public:
		AgentService(const AgentOptions& options,
					 std::shared_ptr<Artifact::IDownloadSource> store,
					 std::shared_ptr<Messaging::IMessagePublisher> publisher = nullptr,
					 std::shared_ptr<Deploy::DeploymentEngine> engine = nullptr,
					 std::shared_ptr<Process::ISystemControl> system = nullptr);

		auto handle(const std::string& raw_message) -> std::expected<void, std::string>;

		auto watchdog(void) -> void;
		auto commands(void) const -> std::vector<std::string>;

		auto last_report(void) const -> std::string;

	private:
		auto execute(const AgentMessage& message, const boost::json::object& payload, const std::string& request_id) -> std::expected<void, std::string>;
		auto download_version(const boost::json::object& object) -> std::expected<void, std::string>;
		auto apply_version(const boost::json::object& object) -> std::expected<void, std::string>;
		auto current_status(const boost::json::object& object) -> std::expected<void, std::string>;
		auto clean_old_version(const boost::json::object& object) -> std::expected<void, std::string>;
		auto rollback_version(const boost::json::object& object) -> std::expected<void, std::string>;
		auto update_configuration(const boost::json::object& object) -> std::expected<void, std::string>;
		auto restart_service(const boost::json::object& object) -> std::expected<void, std::string>;
		auto reboot_device(const boost::json::object& object) -> std::expected<void, std::string>;

		auto version_directory(const std::string& release_id) const -> std::string;

		auto report(const std::string& command, const std::string& reply_queue_url, const std::expected<void, std::string>& outcome, const std::string& request_id = {})
			-> void;

		auto permanent(const std::string& reason) -> std::unexpected<std::string>;

		auto record_failure(const std::string& raw_message) -> uint32_t;
		auto forget_failure(void) -> void;

		mutable std::mutex command_mutex_;
		AgentOptions options_;
		std::shared_ptr<Artifact::IDownloadSource> store_;
		std::shared_ptr<Messaging::IMessagePublisher> publisher_;
		std::shared_ptr<Deploy::DeploymentEngine> engine_;
		std::shared_ptr<Process::ISystemControl> system_;

		std::map<std::string, std::function<std::expected<void, std::string>(const boost::json::object&)>> messages_;

		std::string last_report_;

		bool failure_is_permanent_;

		std::string failing_message_;
		uint32_t failing_attempts_;
	};
}
