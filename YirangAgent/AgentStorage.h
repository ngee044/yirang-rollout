#pragma once

#include <expected>
#include <string>
#include <filesystem>
#include <vector>

namespace YirangAgent
{
	class AgentStorage
	{
	public:
		AgentStorage(void) = default;
		~AgentStorage(void);
		AgentStorage(const AgentStorage&) = delete;
		auto operator=(const AgentStorage&) -> AgentStorage& = delete;
		auto prepare(const std::string& version_root, const std::string& service_root) -> std::expected<void, std::string>;

	private:
		auto lock(const std::filesystem::path& root) -> std::expected<void, std::string>;
#ifdef _WIN32
		std::vector<void*> locks_;
#else
		std::vector<int> locks_;
#endif
	};

	auto validate_storage_paths(const std::string& version_root, const std::string& service_root) -> std::expected<void, std::string>;
	auto command_history_path(const std::string& version_root, const std::string& service_root) -> std::expected<std::filesystem::path, std::string>;
}
