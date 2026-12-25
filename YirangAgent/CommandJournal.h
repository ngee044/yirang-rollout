#pragma once

#include <boost/json/object.hpp>

#include <expected>
#include <filesystem>
#include <optional>
#include <string>

namespace YirangAgent
{
	struct Receipt
	{
		std::optional<bool> success;
		std::string detail;
	};

	class CommandJournal
	{
	public:
		CommandJournal(const std::string& service_root, const std::string& version_root);
		auto begin(const std::string& id, const std::string& command, const std::string& payload) -> std::expected<std::optional<Receipt>, std::string>;
		auto finish(const std::string& id, bool success, const std::string& detail) -> std::expected<void, std::string>;

	private:
		std::expected<std::filesystem::path, std::string> path_;
		std::string fallback_version_root_;
		boost::json::object entries_;
	};
}
