#pragma once

#include <boost/json/object.hpp>

#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace Storage
{
	class ConfigurationReader
	{
	public:
		explicit ConfigurationReader(const boost::json::object& root);
		auto read(std::string_view key, std::string& target) -> void;
		auto read(std::string_view key, int& target) -> void;
		auto read(std::string_view key, bool& target) -> void;
		auto read(std::string_view key, std::vector<std::string>& target) -> void;
		auto result(void) const -> std::expected<void, std::string>;

	private:
		auto find(std::string_view key) -> const boost::json::value*;
		const boost::json::object& root_;
		std::expected<void, std::string> result_;
	};
}
