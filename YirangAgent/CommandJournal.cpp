#include "CommandJournal.h"

#include "AgentStorage.h"
#include "CommandNames.h"
#include "JsonFile.h"
#include "ReleaseManifest.h"

#include <boost/json.hpp>

#include <chrono>
#include <ctime>
#include <format>
#include <vector>

namespace YirangAgent
{
	namespace
	{
		auto read_history(const std::filesystem::path& path, std::time_t oldest) -> std::expected<boost::json::object, std::string>
		{
			std::error_code error;
			const auto status = std::filesystem::symlink_status(path, error);
			if (error == std::errc::no_such_file_or_directory || (!error && !std::filesystem::exists(status)))
			{
				return boost::json::object{};
			}
			if (error)
			{
				return std::unexpected(error.message());
			}
			auto history = Storage::read_json_object(path);
			if (!history)
			{
				return std::unexpected(history.error().message);
			}
			std::vector<std::string> expired;
			for (const auto& [key, value] : *history)
			{
				const auto* time = value.is_object() ? value.as_object().if_contains("at") : nullptr;
				if (time == nullptr || !time->is_int64())
				{
					return std::unexpected("corrupt command history timestamp");
				}
				if (time->as_int64() < oldest)
				{
					expired.emplace_back(key);
				}
			}
			for (const auto& key : expired)
			{
				history->erase(key);
			}

			return std::move(*history);
		}
	}

	CommandJournal::CommandJournal(const std::string& service_root, const std::string& version_root)
		: path_(command_history_path(version_root, service_root)), fallback_version_root_(service_root.empty() ? "" : version_root)
	{
	}

	auto CommandJournal::begin(const std::string& id, const std::string& command, const std::string& payload) -> std::expected<std::optional<Receipt>, std::string>
	{
		if (!path_)
		{
			return std::unexpected(path_.error());
		}
		std::error_code error;
		std::filesystem::create_directories(path_->parent_path(), error);
		if (error)
		{
			return std::unexpected(std::format("cannot create command history directory: {}", error.message()));
		}

		const auto now = std::chrono::system_clock::now();
		const auto oldest = std::chrono::system_clock::to_time_t(now - std::chrono::days(15));
		auto history = read_history(*path_, oldest);
		if (!history)
		{
			return std::unexpected(history.error());
		}
		entries_ = std::move(*history);
		if (!fallback_version_root_.empty() && !entries_.contains(id))
		{
			auto fallback = command_history_path(fallback_version_root_, {});
			if (!fallback)
			{
				return std::unexpected(fallback.error());
			}
			auto earlier = read_history(*fallback, oldest);
			if (!earlier)
			{
				return std::unexpected(earlier.error());
			}
			if (auto* entry = earlier->if_contains(id))
			{
				entries_[id] = std::move(*entry);
			}
		}

		auto fingerprint = Release::ReleaseManifest::text_sha256(command + "\n" + payload);
		if (!fingerprint)
		{
			return std::unexpected(fingerprint.error());
		}
		if (auto* previous = entries_.if_contains(id))
		{
			const auto& entry = previous->as_object();
			const auto* saved = entry.if_contains("fingerprint");
			if (!saved || !saved->is_string() || saved->as_string() != *fingerprint)
			{
				return Receipt{ false, "request_id already used for another command or payload" };
			}
			const auto* success = entry.if_contains("success");
			const auto* detail = entry.if_contains("detail");
			if (success && success->is_bool() && detail && detail->is_string())
			{
				return Receipt{ success->as_bool(), std::string(detail->as_string()) };
			}
			if (command == Contract::Commands::kDownloadVersion && !success && !detail)
			{
				return std::nullopt;
			}
			return Receipt{ std::nullopt, "interrupted command, outcome unknown; inspect the device before issuing a new request" };
		}

		entries_[id] = boost::json::object{ { "at", static_cast<int64_t>(std::chrono::system_clock::to_time_t(now)) }, { "fingerprint", *fingerprint } };
		auto saved = Storage::write_json_object(*path_, entries_);
		if (!saved)
		{
			return std::unexpected(saved.error());
		}
		return std::nullopt;
	}

	auto CommandJournal::finish(const std::string& id, bool success, const std::string& detail) -> std::expected<void, std::string>
	{
		auto& entry = entries_.at(id).as_object();
		entry["success"] = success;
		entry["detail"] = detail;
		return Storage::write_json_object(*path_, entries_);
	}
}
