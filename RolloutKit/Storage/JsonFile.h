#pragma once

#include <boost/json/object.hpp>

#include <expected>
#include <filesystem>
#include <string>

namespace Storage
{
	enum class TemporaryName
	{
		Fixed,
		Unique
	};

	struct JsonReadError
	{
		std::string message;
		bool invalid_document;
	};

	auto parse_json_object(const std::string& text) -> std::expected<boost::json::object, std::string>;
	auto read_json_object(const std::filesystem::path& path) -> std::expected<boost::json::object, JsonReadError>;
	auto write_json_object(const std::filesystem::path& path, const boost::json::object& document, TemporaryName name = TemporaryName::Fixed)
		-> std::expected<void, std::string>;
}
