#include "JsonFile.h"

#include "FileSync.h"

#include <boost/json.hpp>

#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <format>
#include <fstream>
#include <optional>
#include <sstream>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Storage
{
	namespace
	{
		auto oversized_integer(std::string_view text) -> std::optional<size_t>
		{
			for (size_t index = 0; index < text.size(); ++index)
			{
				if (text[index] == '"')
				{
					for (++index; index < text.size() && text[index] != '"'; ++index)
					{
						index += text[index] == '\\' ? 1 : 0;
					}
					continue;
				}
				if (text[index] != '-' && (text[index] < '0' || text[index] > '9'))
				{
					continue;
				}

				const auto number = text.substr(index, text.find_first_not_of("+-.0123456789eE", index) - index);
				const auto* last = number.data() + number.size();
				int64_t integer = 0;
				uint64_t natural = 0;
				if (number.find_first_of(".eE") == std::string_view::npos && std::from_chars(number.data(), last, integer).ec != std::errc{}
					&& std::from_chars(number.data(), last, natural).ec != std::errc{})
				{
					return index;
				}
				index += number.size() - 1;
			}

			return std::nullopt;
		}

#ifdef _WIN32
		auto write_temporary(const std::filesystem::path& path, const std::string& data, const std::filesystem::path&) -> std::error_code
		{
			const auto file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file == INVALID_HANDLE_VALUE)
			{
				return { static_cast<int>(GetLastError()), std::system_category() };
			}

			DWORD written = 0;
			std::error_code error;
			if (data.size() > MAXDWORD)
			{
				error = std::make_error_code(std::errc::file_too_large);
			}
			else if (!WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) || !FlushFileBuffers(file))
			{
				error = { static_cast<int>(GetLastError()), std::system_category() };
			}
			else if (written != data.size())
			{
				error = std::make_error_code(std::errc::io_error);
			}
			if (!CloseHandle(file) && !error)
			{
				error = { static_cast<int>(GetLastError()), std::system_category() };
			}
			if (error)
			{
				DeleteFileW(path.c_str());
			}
			return error;
		}
#else
		auto write_temporary(const std::filesystem::path& path, const std::string& data, const std::filesystem::path& replaced) -> std::error_code
		{
			const auto file = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
			if (file < 0)
			{
				return { errno, std::generic_category() };
			}

			std::error_code error;
			size_t offset = 0;
			while (offset < data.size())
			{
				const auto count = ::write(file, data.data() + offset, data.size() - offset);
				if (count < 0 && errno == EINTR)
				{
					continue;
				}
				if (count <= 0)
				{
					error = { count == 0 ? EIO : errno, std::generic_category() };
					break;
				}
				offset += static_cast<size_t>(count);
			}

			struct stat existing{};
			if (!error && ::lstat(replaced.c_str(), &existing) == 0 && S_ISREG(existing.st_mode) && ::fchmod(file, existing.st_mode & 0777) < 0)
			{
				error = { errno, std::generic_category() };
			}
			if (!error && ::fsync(file) < 0)
			{
				error = { errno, std::generic_category() };
			}
			if (::close(file) < 0 && !error)
			{
				error = { errno, std::generic_category() };
			}
			if (error)
			{
				::unlink(path.c_str());
			}
			return error;
		}
#endif
	}

	auto parse_json_object(const std::string& text) -> std::expected<boost::json::object, std::string>
	{
		boost::json::parse_options options;
		options.numbers = boost::json::number_precision::precise;
		boost::system::error_code error;
		auto parsed = boost::json::parse(text, error, {}, options);
		if (error)
		{
			return std::unexpected(error.message());
		}
		if (!parsed.is_object())
		{
			return std::unexpected("root is not a JSON object");
		}

		const auto position = oversized_integer(text);
		if (position)
		{
			return std::unexpected(std::format("the integer at byte {} does not fit in 64 bits", *position + 1));
		}

		return std::move(parsed.as_object());
	}

	auto read_json_object(const std::filesystem::path& path) -> std::expected<boost::json::object, JsonReadError>
	{
		std::error_code status_error;
		if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path, status_error)))
		{
			return std::unexpected(JsonReadError{ std::format("cannot open '{}' as a regular file", path.string()), false });
		}
		std::ifstream source(path, std::ios::binary);
		if (!source.is_open())
		{
			return std::unexpected(JsonReadError{ std::format("cannot open '{}'", path.string()), false });
		}
		std::ostringstream buffer;
		char bytes[8192];
		while (source.read(bytes, sizeof(bytes)) || source.gcount() > 0)
		{
			buffer.write(bytes, source.gcount());
		}
		if (!source.eof() || source.bad() || !buffer)
		{
			return std::unexpected(JsonReadError{ std::format("cannot read '{}'", path.string()), false });
		}
		auto parsed = parse_json_object(buffer.str());
		if (!parsed)
		{
			return std::unexpected(JsonReadError{ std::format("cannot parse '{}': {}", path.string(), parsed.error()), true });
		}

		return std::move(*parsed);
	}

	auto write_json_object(const std::filesystem::path& path, const boost::json::object& document, TemporaryName name) -> std::expected<void, std::string>
	{
		auto temporary = path;
		if (name == TemporaryName::Unique)
		{
			temporary += std::format(".{}", std::chrono::steady_clock::now().time_since_epoch().count());
		}
		temporary += ".tmp";
		auto error = write_temporary(temporary, boost::json::serialize(document), path);
		if (error)
		{
			return std::unexpected(std::format("cannot write '{}': {}", temporary.string(), error.message()));
		}

#ifdef _WIN32
		if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		{
			error = { static_cast<int>(GetLastError()), std::system_category() };
		}
#else
		std::filesystem::rename(temporary, path, error);
#endif
		if (error)
		{
			std::error_code ignored;
			std::filesystem::remove(temporary, ignored);
			return std::unexpected(std::format("cannot publish '{}': {}", path.string(), error.message()));
		}
		return sync_directory(path.parent_path());
	}
}
