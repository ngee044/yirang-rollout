#include "DirectorySwap.h"

#include "FileSync.h"
#include "ReleasePath.h"

#include <chrono>
#include <format>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace Storage
{
	namespace
	{
		auto move_directory(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& error) -> void
		{
#ifdef _WIN32
			error.clear();
			if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH))
			{
				error = { static_cast<int>(GetLastError()), std::system_category() };
			}
#else
			std::filesystem::rename(from, to, error);
#endif
		}
	}

	auto discard_directory(const std::filesystem::path& path) -> std::expected<void, std::string>
	{
		std::error_code error;
		std::filesystem::remove_all(path, error);
		if (!error)
		{
			return {};
		}

		const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
		std::error_code moved;
		move_directory(path, path.parent_path() / std::format("{}discard-{}", kStagingPrefix, stamp), moved);
		if (moved)
		{
			return std::unexpected(std::format("cannot clear '{}': {}", path.string(), error.message()));
		}

		return {};
	}

	auto publish_directory(const std::filesystem::path& root, const std::string& release_id, bool keep_retired) -> std::expected<void, std::string>
	{
		auto valid = validate_release_directory(root, release_id);
		if (!valid)
		{
			return valid;
		}
		const auto target = (root / release_id).string();
		const auto staging = (root / (kStagingPrefix + release_id)).string();
		const auto retired = (root / (kRetiredPrefix + release_id)).string();

		std::error_code error;
		if (!std::filesystem::is_directory(std::filesystem::symlink_status(staging, error)))
		{
			return std::unexpected(std::format("missing or invalid staging directory '{}'", staging));
		}
		const bool replacing = std::filesystem::exists(target, error);
		if (error)
		{
			return std::unexpected(std::format("cannot inspect '{}': {}", target, error.message()));
		}

		if (keep_retired && !replacing)
		{
			return std::unexpected("missing active directory for replacement");
		}
		if (replacing)
		{
			auto cleared = discard_directory(retired);
			if (!cleared)
			{
				return cleared;
			}

			move_directory(target, retired, error);
			if (error)
			{
				return std::unexpected(std::format("cannot set '{}' aside: {}", target, error.message()));
			}
		}

		move_directory(staging, target, error);
		if (error)
		{
			const auto reason = error.message();

			std::error_code restore;
			if (replacing)
			{
				move_directory(retired, target, restore);
			}

			if (replacing && restore)
			{
				return std::unexpected(std::format("cannot publish '{}': {} (the release it replaces is left at '{}')", target, reason, retired));
			}

			return std::unexpected(std::format("cannot publish '{}': {}", target, reason));
		}

		auto synced = sync_directory(root);
		if (!synced || keep_retired || !replacing)
		{
			return synced;
		}

		(void)discard_directory(retired);

		return sync_directory(root);
	}

	auto restore_retired(const std::filesystem::path& root, const std::string& release_id) -> std::expected<void, std::string>
	{
		auto valid = validate_release_directory(root, release_id);
		if (!valid)
		{
			return valid;
		}
		const auto retired = root / (kRetiredPrefix + release_id);
		const auto target = root / release_id;
		std::error_code error;
		const auto backup = std::filesystem::symlink_status(retired, error);
		if (error == std::errc::no_such_file_or_directory && std::filesystem::is_directory(std::filesystem::symlink_status(target, error)))
		{
			return {};
		}
		if (!std::filesystem::is_directory(backup))
		{
			return std::unexpected("missing or invalid saved installation");
		}
		const auto staging = root / (kStagingPrefix + release_id);
		if (std::filesystem::exists(target, error))
		{
			move_directory(target, staging, error);
		}
		if (!error)
		{
			move_directory(retired, target, error);
		}
		if (error)
		{
			return std::unexpected(std::format("cannot restore '{}': {}", release_id, error.message()));
		}
		std::filesystem::remove_all(staging, error);
		return sync_directory(root);
	}

	static auto recover(const std::filesystem::path& root, const std::set<std::string>* protected_ids, const std::string& replacement) -> std::expected<void, std::string>
	{
		std::error_code error;
		const auto type = std::filesystem::symlink_status(root, error);
		if (error == std::errc::no_such_file_or_directory)
		{
			return {};
		}
		if (error || !std::filesystem::is_directory(type))
		{
			return std::unexpected(std::format("invalid storage root '{}'", root.string()));
		}
		std::filesystem::directory_iterator entry(root, error);
		if (error == std::errc::no_such_file_or_directory)
		{
			return {};
		}
		std::vector<std::filesystem::path> stale;
		for (; !error && entry != std::filesystem::directory_iterator{}; entry.increment(error))
		{
			if (is_internal_name(entry->path().filename().string()))
			{
				stale.push_back(entry->path());
			}
		}
		if (error)
		{
			return std::unexpected(std::format("cannot inspect '{}': {}", root.string(), error.message()));
		}

		for (const auto& path : stale)
		{
			const auto name = path.filename().string();
			const auto id = name.starts_with(kRetiredPrefix) ? name.substr(std::string_view(kRetiredPrefix).size()) : std::string{};
			if (!id.empty() && validate_release_id(id) && (!protected_ids || protected_ids->contains(id)) && !std::filesystem::exists(root / id, error) && !error)
			{
				if (!std::filesystem::is_directory(std::filesystem::symlink_status(path, error)))
				{
					return std::unexpected(std::format("cannot restore invalid release '{}'", path.string()));
				}
				move_directory(path, root / id, error);
			}
			else if (!error && id.empty())
			{
				std::error_code ignored;
				std::filesystem::remove_all(path, ignored);
			}
			else if (!error && id != replacement)
			{
				auto cleared = discard_directory(path);
				if (!cleared)
				{
					return cleared;
				}
			}
			if (error)
			{
				return std::unexpected(std::format("cannot recover '{}': {}", path.string(), error.message()));
			}
		}
		if (stale.empty())
		{
			return {};
		}
		return sync_directory(root);
	}

	auto recover_downloads(const std::filesystem::path& root) -> std::expected<void, std::string> { return recover(root, nullptr, {}); }

	auto recover_directories(const std::filesystem::path& root, const std::set<std::string>& protected_ids, const std::string& replacement)
		-> std::expected<void, std::string>
	{
		return recover(root, &protected_ids, replacement);
	}
}
