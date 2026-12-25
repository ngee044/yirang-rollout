#include "AgentService.h"
#include "CommandJournal.h"
#include "AgentStorage.h"

#include "ArtifactKey.h"
#include "DirectorySwap.h"
#include "FileSync.h"
#include "JsonFile.h"
#include "Logger.h"
#include "ReleaseManifest.h"

#include <boost/json.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <thread>
#include <format>

using namespace Utilities;

namespace YirangAgent
{
	namespace
	{
		auto read_string(const boost::json::object& object, const char* key) -> std::expected<std::string, std::string>
		{
			if (!object.contains(key) || !object.at(key).is_string())
			{
				return std::unexpected(std::format("payload field '{}' is missing or not a string", key));
			}

			return std::string(object.at(key).as_string());
		}

		auto parse_object(const std::string& payload) -> std::expected<boost::json::object, std::string>
		{
			boost::json::value parsed;
			try
			{
				parsed = boost::json::parse(payload);
			}
			catch (const std::exception& exception)
			{
				return std::unexpected(std::format("cannot parse payload: {}", exception.what()));
			}

			if (!parsed.is_object())
			{
				return std::unexpected("payload is not a JSON object");
			}

			return parsed.as_object();
		}

		auto merge_object(boost::json::object& target, const boost::json::object& changes) -> uint32_t
		{
			uint32_t changed = 0;

			for (const auto& [key, value] : changes)
			{
				auto* existing = target.if_contains(key);

				if (existing != nullptr && existing->is_object() && value.is_object())
				{
					changed += merge_object(existing->as_object(), value.as_object());

					continue;
				}

				if (existing != nullptr && *existing == value)
				{
					continue;
				}

				target[key] = value;
				++changed;
			}

			return changed;
		}

		auto request_identifier(const boost::json::object& object) -> std::expected<std::string, std::string>
		{
			if (!object.contains("request_id"))
			{
				return std::string{};
			}
			auto id = read_string(object, "request_id");
			if (!id || id->empty() || id->size() > 96
				|| !std::ranges::all_of(*id, [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'; }))
			{
				return std::unexpected("invalid request_id");
			}
			return id;
		}

		auto validated_release_id(const boost::json::object& object) -> std::expected<std::string, std::string>
		{
			auto release_id = read_string(object, "release_id");
			if (!release_id)
			{
				return std::unexpected(release_id.error());
			}

			auto valid = Artifact::validate_release_id(release_id.value());
			if (!valid)
			{
				return std::unexpected(valid.error());
			}

			return release_id.value();
		}

		class PartialDownloadGuard
		{
		public:
			explicit PartialDownloadGuard(std::string directory) : directory_(std::move(directory)), keep_(false) {}

			~PartialDownloadGuard(void)
			{
				if (keep_)
				{
					return;
				}

				std::error_code ignored;
				std::filesystem::remove_all(directory_, ignored);
			}

			PartialDownloadGuard(const PartialDownloadGuard&) = delete;
			auto operator=(const PartialDownloadGuard&) -> PartialDownloadGuard& = delete;

			auto keep(void) -> void { keep_ = true; }

		private:
			std::string directory_;
			bool keep_;
		};
	}

	auto log_stage(std::string_view stage, const std::string& release_id) -> void
	{
		const auto data = boost::json::object{ { "component", "yirang-agent" }, { "release_id", release_id }, { "stage", std::string(stage) } };
		Logger::handle().write(LogTypes::Information, boost::json::serialize(data));
	}

	AgentService::AgentService(const AgentOptions& options,
							   std::shared_ptr<Artifact::IDownloadSource> store,
							   std::shared_ptr<Messaging::IMessagePublisher> publisher,
							   std::shared_ptr<Deploy::DeploymentEngine> engine,
							   std::shared_ptr<Process::ISystemControl> system)
		: options_(options)
		, store_(std::move(store))
		, publisher_(std::move(publisher))
		, engine_(std::move(engine))
		, system_(std::move(system))
		, messages_()
		, last_report_()
		, failure_is_permanent_(false)
		, failing_message_()
		, failing_attempts_(0)
	{
		messages_.insert({ Commands::kDownloadVersion, std::bind(&AgentService::download_version, this, std::placeholders::_1) });
		messages_.insert({ Commands::kApplyVersion, std::bind(&AgentService::apply_version, this, std::placeholders::_1) });
		messages_.insert({ Commands::kCurrentStatus, std::bind(&AgentService::current_status, this, std::placeholders::_1) });
		messages_.insert({ Commands::kCleanOldVersion, std::bind(&AgentService::clean_old_version, this, std::placeholders::_1) });
		messages_.insert({ Commands::kRollbackVersion, std::bind(&AgentService::rollback_version, this, std::placeholders::_1) });
		messages_.insert({ Commands::kUpdateConfiguration, std::bind(&AgentService::update_configuration, this, std::placeholders::_1) });
		messages_.insert({ Commands::kRestartService, std::bind(&AgentService::restart_service, this, std::placeholders::_1) });
		messages_.insert({ Commands::kRebootDevice, std::bind(&AgentService::reboot_device, this, std::placeholders::_1) });
	}

	auto AgentService::commands(void) const -> std::vector<std::string>
	{
		std::vector<std::string> names;
		names.reserve(messages_.size());

		for (const auto& [name, handler] : messages_)
		{
			names.push_back(name);
		}

		return names;
	}

	auto AgentService::last_report(void) const -> std::string
	{
		std::scoped_lock guard(command_mutex_);
		return last_report_;
	}

	auto AgentService::watchdog(void) -> void
	{
		std::unique_lock guard(command_mutex_, std::try_to_lock);
		if (!guard || !engine_)
		{
			return;
		}
		auto result = engine_->watchdog(std::chrono::steady_clock::now());
		if (!result)
		{
			Logger::handle().write(LogTypes::Error, std::format("stage=watchdog {}", result.error()));
		}
		else if (!result->empty())
		{
			Logger::handle().write(LogTypes::Warning, std::format("stage=watchdog {}", *result));
		}
	}

	auto AgentService::permanent(const std::string& reason) -> std::unexpected<std::string>
	{
		failure_is_permanent_ = true;

		return std::unexpected(reason);
	}

	auto AgentService::record_failure(const std::string& raw_message) -> uint32_t
	{
		if (failing_message_ != raw_message)
		{
			failing_message_ = raw_message;
			failing_attempts_ = 0;
		}

		++failing_attempts_;

		return failing_attempts_;
	}

	auto AgentService::forget_failure(void) -> void
	{
		failing_message_.clear();
		failing_attempts_ = 0;
	}

	auto AgentService::handle(const std::string& raw_message) -> std::expected<void, std::string>
	{
		std::scoped_lock guard(command_mutex_);
		auto parsed = parse_agent_message(raw_message);
		if (!parsed)
		{
			Logger::handle().write(LogTypes::Error, std::format("cannot parse agent message: {}", parsed.error()));
			report(std::string(), std::string(), std::expected<void, std::string>(std::unexpect, parsed.error()));
			forget_failure();

			return {};
		}

		const auto& message = parsed.value();
		const auto payload = parse_object(message.payload);
		if (!payload)
		{
			report(message.command, message.reply_queue_url, std::unexpected(payload.error()));
			forget_failure();
			return {};
		}
		const auto request_id = request_identifier(*payload);

		if (!message.target_group.empty() && message.target_group != options_.group)
		{
			const auto reason = std::format("command '{}' targets group '{}' but this device is in group '{}'", message.command, message.target_group, options_.group);

			Logger::handle().write(LogTypes::Error, reason);
			report(message.command, message.reply_queue_url, std::unexpected(reason), request_id.value_or(""));
			forget_failure();

			return {};
		}

		auto iter = messages_.find(message.command);
		if (iter == messages_.end())
		{
			Logger::handle().write(LogTypes::Error, std::format("command is not found: {}", message.command));
			report(message.command, message.reply_queue_url, std::unexpected(std::format("command is not found: {}", message.command)), request_id.value_or(""));
			forget_failure();

			return {};
		}

		failure_is_permanent_ = false;

		auto outcome = request_id ? execute(message, *payload, *request_id) : std::expected<void, std::string>(permanent(request_id.error()));
		report(message.command, message.reply_queue_url, outcome, request_id.value_or(""));

		if (outcome)
		{
			forget_failure();

			return {};
		}

		if (failure_is_permanent_)
		{
			Logger::handle().write(LogTypes::Error, std::format("'{}' failed permanently and will not be retried: {}", message.command, outcome.error()));
			forget_failure();

			return {};
		}

		const auto attempts = record_failure(raw_message);
		if (attempts >= kMaxTransientAttempts)
		{
			Logger::handle().write(LogTypes::Error, std::format("'{}' failed {} times in a row and will not be retried: {}", message.command, attempts, outcome.error()));
			forget_failure();

			return {};
		}

		return outcome;
	}

	auto AgentService::execute(const AgentMessage& message, const boost::json::object& payload, const std::string& request_id) -> std::expected<void, std::string>
	{
		auto& handler = messages_.at(message.command);
		if (request_id.empty() || message.command == Commands::kCurrentStatus)
		{
			return handler(payload);
		}

		CommandJournal journal(options_.service_root, options_.version_root);
		auto previous = journal.begin(request_id, message.command, message.payload);
		if (!previous)
		{
			return std::unexpected(previous.error());
		}
		if (*previous)
		{
			const auto& saved = **previous;
			if (saved.success.value_or(false))
			{
				last_report_ = saved.detail;
				return {};
			}
			if (saved.success.has_value() || (message.command != Commands::kApplyVersion && message.command != Commands::kRollbackVersion) || !engine_)
			{
				return permanent(saved.detail);
			}
		}

		std::expected<void, std::string> outcome;
		if (*previous)
		{
			auto target = validated_release_id(payload);
			if (!target)
			{
				return permanent(target.error());
			}
			outcome = engine_->confirm_redelivery(*target, request_id);
			if (outcome)
			{
				last_report_ = std::format("confirmed release '{}' after an interrupted command", *target);
			}
		}
		else
		{
			outcome = handler(payload);
		}
		if (!outcome && message.command != Commands::kDownloadVersion)
		{
			failure_is_permanent_ = true;
		}
		if (!outcome && !failure_is_permanent_)
		{
			return outcome;
		}
		auto saved = journal.finish(request_id, outcome.has_value(), outcome ? last_report_ : outcome.error());
		if (!saved)
		{
			failure_is_permanent_ = false;
			return std::unexpected(std::format("cannot record command outcome: {}", saved.error()));
		}
		return outcome;
	}

	auto AgentService::report(const std::string& command,
							  const std::string& reply_queue_url,
							  const std::expected<void, std::string>& outcome,
							  const std::string& request_id) -> void
	{
		const auto& destination = options_.result_queue_url.empty() ? reply_queue_url : options_.result_queue_url;

		if (publisher_ == nullptr || destination.empty() || destination == options_.queue_url)
		{
			return;
		}

		if (options_.result_queue_url.empty() && !options_.queue_url.empty())
		{
			const auto slash = options_.queue_url.rfind('/');
			if (slash == std::string::npos || !destination.starts_with(options_.queue_url.substr(0, slash + 1))
				|| destination.find_first_of("/?#\\", slash + 1) != std::string::npos || destination.size() == slash + 1)
			{
				return;
			}
		}
		boost::json::object body;
		body["device_id"] = options_.device_id;
		body["group"] = options_.group;
		body["command"] = command;
		if (!request_id.empty())
		{
			body["request_id"] = request_id;
		}
		body["success"] = outcome.has_value();
		body["detail"] = outcome.has_value() ? last_report_ : outcome.error();

		auto sent = publisher_->send(destination, boost::json::serialize(body));
		if (!sent)
		{
			Logger::handle().write(LogTypes::Error, std::format("cannot report result for '{}': {}", command, sent.error()));
		}
	}

	auto AgentService::version_directory(const std::string& release_id) const -> std::string
	{
		return (std::filesystem::path(options_.version_root) / release_id).string();
	}

	auto AgentService::download_version(const boost::json::object& object) -> std::expected<void, std::string>
	{
		if (store_ == nullptr)
		{
			return permanent("artifact store is not configured");
		}

		if (options_.version_root.empty())
		{
			return permanent("version_root is not configured");
		}

		auto release_id = validated_release_id(object);
		if (!release_id)
		{
			return permanent(release_id.error());
		}

		if (!object.contains("artifacts") || !object.at("artifacts").is_array())
		{
			return permanent("payload field 'artifacts' is missing or not an array");
		}

		if (object.at("artifacts").as_array().empty())
		{
			return permanent("payload field 'artifacts' must not be empty");
		}

		auto safe = validate_storage_paths(options_.version_root, options_.service_root);
		if (!safe)
		{
			return permanent(safe.error());
		}

		auto spelling = Storage::validate_release_directory(options_.version_root, *release_id);
		if (!spelling)
		{
			return permanent(spelling.error());
		}

		log_stage("download", *release_id);
		const auto target = version_directory(*release_id);
		const auto staging = version_directory(Storage::kStagingPrefix + *release_id);

		std::error_code error;
		std::filesystem::remove_all(staging, error);
		if (error)
		{
			return std::unexpected(std::format("cannot clear download staging directory: {}", error.message()));
		}
		std::filesystem::create_directories(staging, error);
		if (error)
		{
			return std::unexpected(std::format("cannot create version directory '{}': {}", target, error.message()));
		}

		auto discard_on_failure = PartialDownloadGuard{ staging };
		std::set<std::string> paths;
		boost::json::object checksums;

		for (const auto& element : object.at("artifacts").as_array())
		{
			if (!element.is_object())
			{
				return permanent("artifact entry is not an object");
			}

			const auto& entry = element.as_object();

			auto install_path = read_string(entry, "install_path");
			if (!install_path)
			{
				return permanent(install_path.error());
			}

			auto sha256 = read_string(entry, "sha256");
			if (!sha256)
			{
				return permanent(sha256.error());
			}

			auto key = Artifact::make_object_key(release_id.value(), install_path.value());
			if (!key)
			{
				return permanent(key.error());
			}

			const auto destination = (std::filesystem::path(staging) / *install_path).string();
			if (auto claimed = Storage::claim_install_path(paths, *install_path); !claimed)
			{
				return permanent(claimed.error());
			}
			if (std::filesystem::exists(destination, error))
			{
				return permanent(std::format("duplicate install_path '{}'", *install_path));
			}

			auto url = read_string(entry, "download_url");
			if (!url || url->empty())
			{
				return permanent("artifact download_url is required");
			}
			for (int attempt = 0;; ++attempt)
			{
				auto downloaded = store_->download(*key, *url, destination);
				if (downloaded)
				{
					break;
				}
				if (downloaded.error().permanent)
				{
					return permanent(downloaded.error().message);
				}
				if (attempt == 2)
				{
					return std::unexpected(downloaded.error().message);
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(100 << attempt));
			}

			auto actual = Release::ReleaseManifest::file_sha256(destination);
			if (!actual)
			{
				return std::unexpected(actual.error());
			}

			if (actual.value() != sha256.value())
			{
				return permanent(std::format("sha256 mismatch for '{}': expected {}, got {}", install_path.value(), sha256.value(), actual.value()));
			}
			checksums[*install_path] = *actual;
		}

		auto indexed = Storage::write_json_object(std::filesystem::path(staging) / Storage::kChecksumsFile, checksums);
		if (!indexed)
		{
			return indexed;
		}
		if (auto synced = Storage::sync_tree(staging); !synced)
		{
			return synced;
		}
		auto published = Storage::publish_directory(options_.version_root, *release_id);
		if (!published)
		{
			return published;
		}
		discard_on_failure.keep();
		log_stage("verified", *release_id);

		last_report_ = std::format("downloaded release '{}' into '{}'", release_id.value(), target);
		Logger::handle().write(LogTypes::Information, last_report_);

		return {};
	}

	auto AgentService::clean_old_version(const boost::json::object& object) -> std::expected<void, std::string>
	{
		(void)object;

		if (options_.version_root.empty())
		{
			return permanent("version_root is not configured");
		}

		std::error_code error;
		if (!std::filesystem::is_directory(options_.version_root, error))
		{
			last_report_ = std::format("version_root '{}' is not a directory — nothing to clean", options_.version_root);

			return {};
		}

		auto safe_paths = validate_storage_paths(options_.version_root, options_.service_root);
		if (!safe_paths)
		{
			return permanent(safe_paths.error());
		}

		std::filesystem::directory_iterator entry(options_.version_root, error);
		if (error)
		{
			return std::unexpected(std::format("cannot list '{}': {}", options_.version_root, error.message()));
		}

		uint32_t removed = 0;
		const std::filesystem::directory_iterator last;
		while (entry != last)
		{
			if (entry->path().filename() == Storage::kAgentLockFile)
			{
				entry.increment(error);
				if (error)
				{
					return std::unexpected(std::format("cannot walk '{}': {}", options_.version_root, error.message()));
				}
				continue;
			}
			std::error_code remove_error;
			std::filesystem::remove_all(entry->path(), remove_error);
			if (remove_error)
			{
				return std::unexpected(std::format("cannot remove '{}': {}", entry->path().string(), remove_error.message()));
			}

			++removed;

			entry.increment(error);
			if (error)
			{
				return std::unexpected(std::format("cannot walk '{}': {}", options_.version_root, error.message()));
			}
		}

		last_report_ = std::format("removed {} version directories from '{}'", removed, options_.version_root);
		Logger::handle().write(LogTypes::Information, last_report_);

		return {};
	}

	auto AgentService::current_status(const boost::json::object& object) -> std::expected<void, std::string>
	{
		(void)object;

		std::error_code error;

		std::filesystem::path target = options_.version_root.empty() ? std::filesystem::current_path(error) : std::filesystem::path(options_.version_root);
		while (!target.empty() && !std::filesystem::exists(target, error) && target.has_parent_path() && target.parent_path() != target)
		{
			target = target.parent_path();
		}

		if (target.empty() || !std::filesystem::exists(target, error))
		{
			target = std::filesystem::current_path(error);
		}

		const auto space = std::filesystem::space(target, error);
		if (error)
		{
			return std::unexpected(std::format("cannot query disk space for '{}': {}", target.string(), error.message()));
		}

		boost::json::object report;
		report["device_id"] = options_.device_id;
		report["group"] = options_.group;
		report["version_root"] = options_.version_root;
		report["disk_probe_path"] = target.string();
		report["disk_capacity_bytes"] = static_cast<uint64_t>(space.capacity);
		report["disk_free_bytes"] = static_cast<uint64_t>(space.free);
		report["disk_available_bytes"] = static_cast<uint64_t>(space.available);
		report["hardware_concurrency"] = static_cast<uint64_t>(std::thread::hardware_concurrency());

		boost::json::array versions;
		if (!options_.version_root.empty() && std::filesystem::is_directory(options_.version_root, error))
		{
			std::error_code walk_error;
			std::filesystem::directory_iterator entry(options_.version_root, walk_error);

			const std::filesystem::directory_iterator last;
			while (!walk_error && entry != last)
			{
				if (entry->is_directory(error) && !Storage::is_internal_name(entry->path().filename().string()))
				{
					versions.push_back(boost::json::value(entry->path().filename().string()));
				}

				entry.increment(walk_error);
			}

			if (walk_error)
			{
				report["downloaded_versions_error"] = walk_error.message();
			}
		}
		report["downloaded_versions"] = versions;

		last_report_ = boost::json::serialize(report);
		Logger::handle().write(LogTypes::Information, last_report_);

		return {};
	}

	auto AgentService::apply_version(const boost::json::object& object) -> std::expected<void, std::string>
	{
		auto release_id = validated_release_id(object);
		if (!release_id)
		{
			return permanent(release_id.error());
		}

		if (engine_ == nullptr)
		{
			return permanent("deployment engine is not configured (service_root or service.executable is missing)");
		}

		auto spelling = Storage::validate_release_directory(options_.version_root, *release_id);
		if (!spelling)
		{
			return permanent(spelling.error());
		}
		auto applied = engine_->apply(*release_id, version_directory(*release_id), request_identifier(object).value_or(""));
		if (!applied)
		{
			return permanent(applied.error());
		}

		last_report_ = engine_->last_detail();
		Logger::handle().write(LogTypes::Information, last_report_);

		return {};
	}

	auto AgentService::rollback_version(const boost::json::object& object) -> std::expected<void, std::string>
	{
		auto release_id = validated_release_id(object);
		if (!release_id)
		{
			return permanent(release_id.error());
		}

		if (engine_ == nullptr)
		{
			return permanent("deployment engine is not configured (service_root or service.executable is missing)");
		}

		auto reverted = engine_->rollback_to(*release_id, request_identifier(object).value_or(""));
		if (!reverted)
		{
			return permanent(reverted.error());
		}

		last_report_ = engine_->last_detail();
		Logger::handle().write(LogTypes::Information, last_report_);

		return {};
	}

	auto AgentService::update_configuration(const boost::json::object& object) -> std::expected<void, std::string>
	{
		auto relative = read_string(object, "path");
		if (!relative)
		{
			return permanent(relative.error());
		}

		auto allowed = Storage::validate_relative_path(relative.value(), "path");
		if (!allowed)
		{
			return permanent(allowed.error());
		}

		const auto* values = object.if_contains("values");
		if (values == nullptr || !values->is_object())
		{
			return permanent("payload requires a 'values' object");
		}

		if (engine_ == nullptr)
		{
			return permanent("deployment engine is not configured (service_root or service.executable is missing)");
		}

		auto release_root = engine_->active_release_directory();
		if (!release_root)
		{
			return permanent(release_root.error());
		}

		auto target = Storage::regular_file(*release_root, *relative);
		if (!target)
		{
			return permanent(target.error());
		}

		auto document = Storage::read_json_object(*target);
		if (!document)
		{
			return permanent(document.error().message);
		}

		const auto changed = merge_object(document.value(), values->as_object());

		auto written = Storage::write_json_object(*target, *document, Storage::TemporaryName::Unique);
		if (!written)
		{
			return std::unexpected(written.error());
		}

		last_report_ = std::format("updated {} key(s) in '{}' — the service reads it on the next start (restart_service)", changed, relative.value());
		Logger::handle().write(LogTypes::Information, last_report_);

		return {};
	}

	auto AgentService::restart_service(const boost::json::object& object) -> std::expected<void, std::string>
	{
		if (engine_ == nullptr)
		{
			return permanent("deployment engine is not configured (service_root or service.executable is missing)");
		}

		auto restarted = engine_->restart();
		if (!restarted)
		{
			return permanent(restarted.error());
		}

		last_report_ = engine_->last_detail();
		Logger::handle().write(LogTypes::Information, last_report_);

		return {};
	}

	auto AgentService::reboot_device(const boost::json::object& object) -> std::expected<void, std::string>
	{
		if (system_ == nullptr)
		{
			return permanent("rebooting is not available on this platform");
		}

		auto requested = system_->request_reboot();
		if (!requested)
		{
			return permanent(requested.error());
		}

		last_report_ = std::format("reboot scheduled in {} minute(s)", Process::kRebootDelayMinutes);
		Logger::handle().write(LogTypes::Information, last_report_);

		return {};
	}
}
