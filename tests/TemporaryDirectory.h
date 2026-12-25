#pragma once

#include <gtest/gtest.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>

namespace TestSupport
{
	class TemporaryDirectory
	{
	public:
		TemporaryDirectory(void)
		{
#ifdef _WIN32
			const auto base = std::filesystem::current_path();
#else
			const auto base = std::filesystem::temp_directory_path();
#endif
			std::random_device random;
			do
			{
				root_ = base / ("yirang-test-" + std::to_string(random()) + "-" + std::to_string(random()));
			} while (!std::filesystem::create_directory(root_));
		}
		TemporaryDirectory(const TemporaryDirectory&) = delete;
		auto operator=(const TemporaryDirectory&) -> TemporaryDirectory& = delete;

		~TemporaryDirectory(void)
		{
			std::error_code ignored;
			std::filesystem::remove_all(root_, ignored);
		}

		auto root(void) const -> const std::filesystem::path& { return root_; }

		auto path(const std::string& name = {}) const -> std::string { return name.empty() ? root_.string() : (root_ / name).string(); }

		auto write(const std::string& name, const std::string& data) const -> std::string
		{
			const auto file = root_ / name;
			std::filesystem::create_directories(file.parent_path());
			std::ofstream output(file, std::ios::binary);
			output << data;
			return file.string();
		}

		auto read(const std::string& name) const -> std::string
		{
			std::ifstream input(root_ / name, std::ios::binary);
			std::ostringstream buffer;
			buffer << input.rdbuf();
			return buffer.str();
		}

		auto wait_for(const std::string& name, std::chrono::seconds timeout) const -> bool
		{
			const auto deadline = std::chrono::steady_clock::now() + timeout;
			while (std::chrono::steady_clock::now() < deadline)
			{
				if (std::filesystem::exists(root_ / name))
				{
					return true;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			return false;
		}

	private:
		std::filesystem::path root_;
	};

	inline auto create_test_link(const std::filesystem::path& target, const std::filesystem::path& link) -> bool
	{
		std::error_code error;
		if (std::filesystem::is_directory(target))
		{
			std::filesystem::create_directory_symlink(target, link, error);
		}
		else
		{
			std::filesystem::create_symlink(target, link, error);
		}
#ifdef _WIN32
		if (error.value() == 1314 || error == std::errc::operation_not_supported)
		{
			return false;
		}
#endif
		EXPECT_FALSE(error) << error.message();
		const bool created = std::filesystem::is_symlink(std::filesystem::symlink_status(link, error));
#ifndef _WIN32
		EXPECT_TRUE(created) << error.message();
#endif
		return created;
	}

	inline auto deletion_is_enforced(void) -> bool
	{
		TemporaryDirectory probe;
		const auto file = probe.write("locked.txt", "locked");
		std::error_code error;
		std::filesystem::permissions(probe.root(), std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec, error);
		if (error)
		{
			return false;
		}
		std::filesystem::remove(file, error);
		const bool enforced = static_cast<bool>(error);
		std::filesystem::permissions(probe.root(), std::filesystem::perms::owner_all, std::filesystem::perm_options::add, error);
		return enforced;
	}
}
