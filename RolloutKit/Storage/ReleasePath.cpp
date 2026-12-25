#include "ReleasePath.h"

#include <utf8proc.h>

#include <algorithm>
#include <format>
#include <string_view>

namespace Storage
{
	namespace
	{
		auto lowercase(std::string_view value) -> std::string
		{
			std::string result;
			result.reserve(value.size());
			while (!value.empty())
			{
				utf8proc_int32_t point{};
				const auto length = utf8proc_iterate(reinterpret_cast<const utf8proc_uint8_t*>(value.data()), static_cast<utf8proc_ssize_t>(value.size()), &point);
				if (length <= 0)
				{
					return {};
				}
				utf8proc_uint8_t encoded[4]{};
				const auto encoded_size = utf8proc_encode_char(utf8proc_tolower(point), encoded);
				result.append(reinterpret_cast<const char*>(encoded), static_cast<size_t>(encoded_size));
				value.remove_prefix(static_cast<size_t>(length));
			}
			return result;
		}

		auto invalid_segment(std::string_view name) -> bool
		{
			if (name.empty() || lowercase(name).empty() || name.back() == '.' || name.back() == ' ' || name.find_first_of(R"(:<>"/\|?*)") != name.npos
				|| std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32; }))
			{
				return true;
			}

			const auto stem = lowercase(name.substr(0, name.find('.')));
			const auto device = std::string_view(stem).substr(std::min<size_t>(stem.size(), 3));
			const auto numbered = (device.size() == 1 && device[0] >= '1' && device[0] <= '9') || device == "¹" || device == "²" || device == "³";
			return stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" || (numbered && (stem.starts_with("com") || stem.starts_with("lpt")));
		}
	}

	auto is_internal_name(const std::string& name) -> bool
	{
		const auto normalized = lowercase(name);
		return normalized.starts_with(kStagingPrefix) || normalized.starts_with(kRetiredPrefix);
	}

	auto validate_release_id(const std::string& release_id) -> std::expected<void, std::string>
	{
		if (release_id.empty())
		{
			return std::unexpected("release_id is required");
		}
		if (release_id.find_first_of("/\\") != std::string::npos)
		{
			return std::unexpected("release_id must not contain a path separator");
		}
		if (is_internal_name(release_id) || lowercase(release_id) == Storage::kAgentLockFile || invalid_segment(release_id))
		{
			return std::unexpected(std::format("release_id contains an invalid filename, path reference or internal name: '{}'", release_id));
		}
		return {};
	}

	auto validate_release_directory(const std::filesystem::path& root, const std::string& release_id) -> std::expected<void, std::string>
	{
		auto valid = validate_release_id(release_id);
		if (!valid)
		{
			return valid;
		}
		const auto target = root / release_id;
		std::error_code error;
		const auto status = std::filesystem::symlink_status(target, error);
		if (error == std::errc::no_such_file_or_directory)
		{
			return {};
		}
		if (!std::filesystem::is_directory(status))
		{
			return std::unexpected(std::format("invalid release directory '{}'", target.string()));
		}
		std::filesystem::directory_iterator entry(root, error);
		for (; !error && entry != std::filesystem::directory_iterator{}; entry.increment(error))
		{
			if (entry->path().filename() == target.filename())
			{
				return {};
			}
		}
		return std::unexpected(std::format("cannot confirm exact directory name '{}'", release_id));
	}

	auto validate_relative_path(const std::string& path, const std::string& label) -> std::expected<void, std::string>
	{
		std::string_view remaining(path);
		while (true)
		{
			const auto end = remaining.find('/');
			if (remaining.substr(0, end) == ".." && label == "install_path")
			{
				return std::unexpected(std::format("{} must not contain '..': '{}'", label, path));
			}
			const auto segment = remaining.substr(0, end);
			const auto normalized = lowercase(segment);
			if (invalid_segment(segment) || normalized == kChecksumsFile || normalized == ".yirang-checksums.json.tmp")
			{
				return std::unexpected(std::format("{} '{}' must be a relative path inside the release directory", label, path));
			}
			if (end == remaining.npos)
			{
				return {};
			}
			remaining.remove_prefix(end + 1);
		}
	}

	auto claim_install_path(std::set<std::string>& claimed, const std::string& path) -> std::expected<void, std::string>
	{
		auto valid = validate_relative_path(path, "install_path");
		if (!valid)
		{
			return valid;
		}
		const auto key = lowercase(path);
		const auto prefix = key + '/';
		const auto child = claimed.lower_bound(prefix);
		if (child != claimed.end() && child->starts_with(prefix))
		{
			return std::unexpected(std::format("install path '{}' conflicts with a directory", path));
		}
		for (auto end = key.find('/'); end != std::string::npos; end = key.find('/', end + 1))
		{
			if (claimed.contains(key.substr(0, end)))
			{
				return std::unexpected(std::format("install path '{}' conflicts with a file", path));
			}
		}
		if (!claimed.insert(key).second)
		{
			return std::unexpected(std::format("duplicate install path '{}'", path));
		}
		return {};
	}

	auto regular_file(const std::filesystem::path& root, const std::string& relative) -> std::expected<std::filesystem::path, std::string>
	{
		auto valid = validate_relative_path(relative, "path");
		if (!valid)
		{
			return std::unexpected(valid.error());
		}

		std::error_code error;
		auto target = root;
		if (!std::filesystem::is_directory(std::filesystem::symlink_status(target, error)))
		{
			return std::unexpected(std::format("invalid release directory '{}'", root.string()));
		}
		for (const auto& component : std::filesystem::path(relative))
		{
			target /= component;
			if (std::filesystem::is_symlink(std::filesystem::symlink_status(target, error)))
			{
				return std::unexpected(std::format("symbolic links are not allowed in '{}'", relative));
			}
			if (error)
			{
				return std::unexpected(std::format("'{}' is missing from the release: {}", relative, error.message()));
			}
		}
		if (!std::filesystem::is_regular_file(target, error))
		{
			return std::unexpected(std::format("'{}' is not a regular file", relative));
		}
		return target;
	}
}
