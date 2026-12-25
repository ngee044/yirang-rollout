#include "ConfigurationReader.h"

#include <boost/json.hpp>

#include <format>
#include <utility>

namespace Storage
{
	namespace
	{
		auto valid_string(const boost::json::value& value) -> bool { return value.is_string() && value.as_string().find('\0') == boost::json::string::npos; }
	}

	ConfigurationReader::ConfigurationReader(const boost::json::object& root) : root_(root) {}

	auto ConfigurationReader::result(void) const -> std::expected<void, std::string> { return result_; }

	auto ConfigurationReader::find(std::string_view key) -> const boost::json::value*
	{
		if (!result_)
		{
			return nullptr;
		}
		const auto split = key.find('.');
		if (split == key.npos)
		{
			return root_.if_contains(key);
		}
		const auto name = key.substr(0, split);
		const auto* section = root_.if_contains(name);
		if (!section)
		{
			return nullptr;
		}
		if (!section->is_object())
		{
			result_ = std::unexpected(std::format("{} must be an object", name));
			return nullptr;
		}
		return section->as_object().if_contains(key.substr(split + 1));
	}

	auto ConfigurationReader::read(std::string_view key, std::string& target) -> void
	{
		if (const auto* value = find(key))
		{
			if (!valid_string(*value))
			{
				result_ = std::unexpected(std::format("{} must be a string without null bytes", key));
				return;
			}
			target = std::string(value->as_string());
		}
	}

	auto ConfigurationReader::read(std::string_view key, int& target) -> void
	{
		if (const auto* value = find(key))
		{
			if (!value->is_int64() || !std::in_range<int>(value->as_int64()))
			{
				result_ = std::unexpected(std::format("{} must be an integer in range", key));
				return;
			}
			target = static_cast<int>(value->as_int64());
		}
	}

	auto ConfigurationReader::read(std::string_view key, bool& target) -> void
	{
		if (const auto* value = find(key))
		{
			if (!value->is_bool())
			{
				result_ = std::unexpected(std::format("{} must be a boolean", key));
				return;
			}
			target = value->as_bool();
		}
	}

	auto ConfigurationReader::read(std::string_view key, std::vector<std::string>& target) -> void
	{
		if (const auto* value = find(key))
		{
			if (!value->is_array())
			{
				result_ = std::unexpected(std::format("{} must be an array", key));
				return;
			}
			std::vector<std::string> parsed;
			for (const auto& item : value->as_array())
			{
				if (!valid_string(item))
				{
					result_ = std::unexpected(std::format("{} must contain only strings without null bytes", key));
					return;
				}
				parsed.emplace_back(item.as_string());
			}
			target = std::move(parsed);
		}
	}
}
