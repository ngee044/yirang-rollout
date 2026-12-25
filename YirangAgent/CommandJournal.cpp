#include "CommandJournal.h"

#include "CommandNames.h"
#include "JsonFile.h"
#include "ReleaseManifest.h"

#include <boost/json.hpp>

#include <chrono>
#include <format>
#include <vector>

namespace YirangAgent
{
	CommandJournal::CommandJournal(const std::string& service_root, const std::string& version_root)
	{
		if (!service_root.empty())
		{
			path_ = std::filesystem::path(service_root) / "commands.json";
		}
		else if (!version_root.empty())
		{
			auto cache = std::filesystem::path(version_root).lexically_normal();
			if (cache.filename().empty())
			{
				cache = cache.parent_path();
			}
			path_ = cache.parent_path() / ("." + cache.filename().string() + ".commands.json");
		}
	}

	auto CommandJournal::begin(const std::string& id, const std::string& command, const std::string& payload) -> std::expected<std::optional<Receipt>, std::string>
	{
		if (path_.empty())
		{
			return std::unexpected("no storage for command history");
		}
		std::error_code error;
		if (!path_.parent_path().empty())
		{
			std::filesystem::create_directories(path_.parent_path(), error);
			if (error)
			{
				return std::unexpected(std::format("cannot create command history directory: {}", error.message()));
			}
		}
		if (std::filesystem::exists(path_, error))
		{
			auto history = Storage::read_json_object(path_);
			if (!history)
			{
				return std::unexpected(history.error().message);
			}
			entries_ = std::move(*history);
		}
		else if (error)
		{
			return std::unexpected(error.message());
		}

		const auto now = std::chrono::system_clock::now();
		const auto oldest = std::chrono::system_clock::to_time_t(now - std::chrono::days(15));
		std::vector<std::string> expired;
		for (const auto& [key, value] : entries_)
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
			entries_.erase(key);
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
		auto saved = Storage::write_json_object(path_, entries_);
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
		return Storage::write_json_object(path_, entries_);
	}
}
