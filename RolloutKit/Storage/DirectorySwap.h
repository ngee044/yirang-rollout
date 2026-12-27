#pragma once

#include <expected>
#include <filesystem>
#include <set>
#include <string>

namespace Storage
{
	auto discard_directory(const std::filesystem::path& path) -> std::expected<void, std::string>;
	auto publish_directory(const std::filesystem::path& root, const std::string& release_id, bool keep_retired = false) -> std::expected<void, std::string>;
	auto restore_retired(const std::filesystem::path& root, const std::string& release_id) -> std::expected<void, std::string>;
	auto recover_downloads(const std::filesystem::path& root) -> std::expected<void, std::string>;
	auto recover_directories(const std::filesystem::path& root, const std::set<std::string>& protected_ids, const std::string& replacement)
		-> std::expected<void, std::string>;
}
