#pragma once

#include <expected>
#include <filesystem>
#include <string>

namespace Storage
{
	auto sync_directory(const std::filesystem::path& directory) -> std::expected<void, std::string>;
	auto sync_tree(const std::filesystem::path& root) -> std::expected<void, std::string>;
}
