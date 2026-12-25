#include "FileSync.h"

#include <cerrno>
#include <format>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace Storage
{
	namespace
	{
		auto flush(const std::filesystem::path& path, bool directory) -> std::error_code
		{
			std::error_code error;
#ifdef _WIN32
			if (directory)
			{
				return {};
			}
			const auto file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
			if (file == INVALID_HANDLE_VALUE)
			{
				return { static_cast<int>(GetLastError()), std::system_category() };
			}
			if (!FlushFileBuffers(file))
			{
				error = { static_cast<int>(GetLastError()), std::system_category() };
			}
			if (!CloseHandle(file) && !error)
			{
				error = { static_cast<int>(GetLastError()), std::system_category() };
			}
#else
			const auto flags = O_RDONLY | O_CLOEXEC | (directory ? O_DIRECTORY : O_NOFOLLOW | O_NONBLOCK);
			const auto file = ::open(path.c_str(), flags);
			if (file < 0)
			{
				return { errno, std::generic_category() };
			}
			while (::fsync(file) < 0)
			{
				if (errno != EINTR)
				{
					error = { errno, std::generic_category() };
					break;
				}
			}
			if (::close(file) < 0 && !error)
			{
				error = { errno, std::generic_category() };
			}
#endif
			return error;
		}
	}

	auto sync_directory(const std::filesystem::path& directory) -> std::expected<void, std::string>
	{
		if (const auto error = flush(directory.empty() ? "." : directory, true))
		{
			return std::unexpected(std::format("cannot sync directory '{}': {}", directory.string(), error.message()));
		}
		return {};
	}

	auto sync_tree(const std::filesystem::path& root) -> std::expected<void, std::string>
	{
		std::error_code error;
		if (!std::filesystem::is_directory(std::filesystem::symlink_status(root, error)))
		{
			return std::unexpected(std::format("cannot sync invalid staging directory '{}'", root.string()));
		}
		std::vector<std::filesystem::path> directories{ root };
		using Iterator = std::filesystem::recursive_directory_iterator;
		for (Iterator entry(root, error); !error && entry != Iterator{}; entry.increment(error))
		{
			const auto type = entry->symlink_status(error);
			if (std::filesystem::is_directory(type))
			{
				directories.push_back(entry->path());
			}
			else if (!std::filesystem::is_regular_file(type))
			{
				return std::unexpected(std::format("invalid staging entry '{}'", entry->path().string()));
			}
			else if (const auto failure = flush(entry->path(), false))
			{
				return std::unexpected(std::format("cannot sync file '{}': {}", entry->path().string(), failure.message()));
			}
		}
		if (error)
		{
			return std::unexpected(std::format("cannot walk '{}': {}", root.string(), error.message()));
		}
		for (auto directory = directories.rbegin(); directory != directories.rend(); ++directory)
		{
			if (auto synced = sync_directory(*directory); !synced)
			{
				return synced;
			}
		}
		return sync_directory(root.parent_path());
	}
}
