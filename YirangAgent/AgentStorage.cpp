#include "AgentStorage.h"
#include "DirectorySwap.h"
#include "FileSync.h"
#include "ReleasePath.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#include <filesystem>
#include <format>

namespace YirangAgent
{
	namespace
	{
		namespace fs = std::filesystem;

		auto resolve(const fs::path& path) -> std::expected<fs::path, std::string>
		{
			std::error_code error;
			const auto absolute = fs::absolute(path, error);
			if (!error)
			{
				auto resolved = fs::weakly_canonical(absolute, error);
				if (!error)
				{
					return resolved.has_relative_path() && resolved.filename().empty() ? resolved.parent_path() : resolved;
				}
			}

			return std::unexpected(std::format("cannot resolve '{}': {}", path.string(), error.message()));
		}

		auto adjacent_history(const fs::path& cache) -> fs::path
		{
			auto name = fs::path(".");
			name += cache.filename();
			name += ".commands.json";
			return cache.parent_path() / name;
		}

		auto check_legacy_history(const fs::path& root) -> std::expected<void, std::string>
		{
			auto cache = resolve(root);
			if (!cache)
			{
				return std::unexpected(cache.error());
			}
			auto previous = root.lexically_normal();
			if (previous.filename().empty())
			{
				previous = previous.parent_path();
			}
			const auto current = adjacent_history(*cache);
			for (const auto& legacy : { root / "...commands.json", adjacent_history(previous) })
			{
				if (legacy == current)
				{
					continue;
				}
				std::error_code error;
				const auto status = fs::symlink_status(legacy, error);
				if (error && error != std::errc::no_such_file_or_directory)
				{
					return std::unexpected(error.message());
				}
				if (fs::is_regular_file(status) && !fs::equivalent(legacy, current, error))
				{
					return std::unexpected(std::format("preserve and migrate legacy command history '{}' before starting the agent", legacy.string()));
				}
			}
			return {};
		}

		auto check_ancestors(const fs::path& path, const fs::path& forbidden, unsigned depth = 0) -> std::expected<void, std::string>
		{
			if (depth >= 40)
			{
				return std::unexpected("too many symbolic links in storage path");
			}

			std::error_code error;
			const auto absolute = fs::absolute(path, error);
			if (error)
			{
				return std::unexpected(error.message());
			}

			auto prefix = absolute.root_path();
			for (const auto& component : absolute.relative_path())
			{
				prefix /= component;
				const auto status = fs::symlink_status(prefix, error);
				if (error && error != std::errc::no_such_file_or_directory)
				{
					return std::unexpected(std::format("cannot inspect '{}': {}", prefix.string(), error.message()));
				}
				if (fs::is_symlink(status))
				{
					const auto target = fs::read_symlink(prefix, error);
					if (error)
					{
						return std::unexpected(error.message());
					}
					auto checked = check_ancestors(prefix.parent_path() / target, forbidden, depth + 1);
					if (!checked)
					{
						return checked;
					}
				}
				auto real = resolve(prefix);
				if (!real)
				{
					return std::unexpected(real.error());
				}

				if (*real == forbidden || (fs::exists(status) && fs::equivalent(prefix, forbidden, error)))
				{
					return std::unexpected("version_root must not overlap service_root or its releases directory");
				}
				prefix = *real;
			}

			return {};
		}
	}

	AgentStorage::~AgentStorage(void)
	{
		for (auto handle : locks_)
		{
#ifdef _WIN32
			CloseHandle(handle);
#else
			::close(handle);
#endif
		}
	}

	auto AgentStorage::lock(const fs::path& root) -> std::expected<void, std::string>
	{
		std::error_code error;
		const bool created = fs::create_directories(root, error);
		if (error)
		{
			return std::unexpected(std::format("cannot create storage '{}': {}", root.string(), error.message()));
		}
		if (created)
		{
			if (auto synced = Storage::sync_directory(root.parent_path()); !synced)
			{
				return synced;
			}
		}
		const auto path = root / Storage::kAgentLockFile;
#ifdef _WIN32
		const auto handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
		if (handle == INVALID_HANDLE_VALUE)
		{
			error = { static_cast<int>(GetLastError()), std::system_category() };
		}
#else
		const auto handle = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
		if (handle < 0 || ::flock(handle, LOCK_EX | LOCK_NB) != 0)
		{
			error = { errno, std::generic_category() };
			if (handle >= 0)
			{
				::close(handle);
			}
		}
#endif
		if (error)
		{
			return std::unexpected(std::format("cannot lock agent storage '{}': {}", root.string(), error.message()));
		}
		locks_.push_back(handle);
		return {};
	}

	auto AgentStorage::prepare(const std::string& version_root, const std::string& service_root) -> std::expected<void, std::string>
	{
		auto valid = validate_storage_paths(version_root, service_root);
		if (!valid)
		{
			return valid;
		}

		std::vector<fs::path> temporary;
		for (const auto* directory : { &version_root, &service_root })
		{
			if (!directory->empty())
			{
				auto locked = lock(*directory);
				if (!locked)
				{
					return locked;
				}
			}
		}
		auto history = command_history_path(version_root, service_root);
		if (!history)
		{
			return std::unexpected(history.error());
		}
		auto checked = check_legacy_history(version_root);
		if (!checked)
		{
			return checked;
		}
		temporary.push_back(*history);
		if (!service_root.empty())
		{
			temporary.push_back(fs::path(service_root) / "state.json");
			temporary.push_back(fs::path(service_root) / "runtime.json");
		}
		for (auto& path : temporary)
		{
			path += ".tmp";
			std::error_code error;
			const auto status = fs::symlink_status(path, error);
			if (error == std::errc::no_such_file_or_directory || (!error && !fs::exists(status)))
			{
				continue;
			}
			if (error || !fs::is_regular_file(status))
			{
				return std::unexpected(std::format("unsafe temporary state file '{}'", path.string()));
			}
			fs::remove(path, error);
			if (error)
			{
				return std::unexpected(std::format("cannot remove '{}' : {}", path.string(), error.message()));
			}
			auto synced = Storage::sync_directory(path.parent_path());
			if (!synced)
			{
				return synced;
			}
		}
		return Storage::recover_downloads(version_root);
	}

	auto validate_storage_paths(const std::string& version_root, const std::string& service_root) -> std::expected<void, std::string>
	{
		if (version_root.empty())
		{
			return std::unexpected("version_root is required");
		}
		auto versions = resolve(version_root);
		if (!versions)
		{
			return std::unexpected(versions.error());
		}
		if (!versions->has_relative_path())
		{
			return std::unexpected("version_root must not be a filesystem root");
		}
		if (service_root.empty())
		{
			return {};
		}

		const auto releases = fs::path(service_root) / "releases";
		std::error_code error;
		if (fs::is_symlink(fs::symlink_status(releases, error)))
		{
			return std::unexpected("service_root releases directory must not be a symbolic link");
		}
		auto safe = check_ancestors(releases, *versions);
		if (!safe)
		{
			return safe;
		}
		const auto installed = resolve(releases);
		if (!installed)
		{
			return std::unexpected(installed.error());
		}

		return check_ancestors(version_root, *installed);
	}

	auto command_history_path(const std::string& version_root, const std::string& service_root) -> std::expected<fs::path, std::string>
	{
		if (!service_root.empty())
		{
			return fs::path(service_root) / "commands.json";
		}
		if (version_root.empty())
		{
			return std::unexpected("no storage for command history");
		}
		auto cache = resolve(version_root);
		if (!cache)
		{
			return std::unexpected(cache.error());
		}
		return adjacent_history(*cache);
	}
}
