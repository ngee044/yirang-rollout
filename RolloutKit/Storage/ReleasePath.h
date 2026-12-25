#pragma once

#include <expected>
#include <filesystem>
#include <set>
#include <string>

namespace Storage
{
	inline constexpr auto kChecksumsFile = ".yirang-checksums.json";
	inline constexpr auto kAgentLockFile = ".agent.lock";
	inline constexpr auto kStagingPrefix = ".staging-";
	inline constexpr auto kRetiredPrefix = ".retired-";

	auto is_internal_name(const std::string& name) -> bool;
	auto validate_release_id(const std::string& release_id) -> std::expected<void, std::string>;
	auto validate_release_directory(const std::filesystem::path& root, const std::string& release_id) -> std::expected<void, std::string>;
	auto validate_relative_path(const std::string& path, const std::string& label) -> std::expected<void, std::string>;
	auto claim_install_path(std::set<std::string>& claimed, const std::string& path) -> std::expected<void, std::string>;
	auto regular_file(const std::filesystem::path& root, const std::string& relative) -> std::expected<std::filesystem::path, std::string>;
}
