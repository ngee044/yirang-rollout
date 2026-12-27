#include "ReleaseInstaller.h"

#include "DirectorySwap.h"
#include "FileSync.h"
#include "JsonFile.h"
#include "ReleasePath.h"
#include "ReleaseManifest.h"

#include <boost/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <set>

namespace Install
{
	namespace
	{
		using Storage::is_internal_name;
		using Storage::kStagingPrefix;
		using Storage::validate_release_id;

		auto protected_releases(const ActivationState& state) -> std::set<std::string> { return { state.active, state.previous, state.recovery }; }

		auto utc_now(void) -> std::string
		{
			const auto time = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());

			std::tm utc{};
#ifdef _WIN32
			gmtime_s(&utc, &time);
#else
			gmtime_r(&time, &utc);
#endif

			return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z", utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);
		}

		auto checksums(const std::filesystem::path& source) -> std::expected<boost::json::object, std::string>
		{
			auto result = Storage::read_json_object(source / Storage::kChecksumsFile);
			if (!result || result->empty())
			{
				return std::unexpected("missing or invalid checksums, download the release again");
			}
			std::set<std::string> paths;
			for (const auto& [name, value] : *result)
			{
				if (!Storage::claim_install_path(paths, std::string(name)) || !value.is_string() || value.as_string().size() != 64)
				{
					return std::unexpected("invalid checksum entry, download the release again");
				}
			}
			return std::move(*result);
		}

		auto has_parent_reference(const std::filesystem::path& relative) -> bool
		{
			for (const auto& element : relative)
			{
				if (element == "..")
				{
					return true;
				}
			}

			return false;
		}
	}

	ReleaseInstaller::ReleaseInstaller(const InstallOptions& options) : options_(options) {}

	auto ReleaseInstaller::options(void) const -> InstallOptions { return options_; }

	auto ReleaseInstaller::releases_root(void) const -> std::string { return (std::filesystem::path(options_.service_root) / "releases").string(); }

	auto ReleaseInstaller::state_path(void) const -> std::string { return (std::filesystem::path(options_.service_root) / "state.json").string(); }

	auto ReleaseInstaller::release_directory(const std::string& release_id) const -> std::string
	{
		return (std::filesystem::path(releases_root()) / release_id).string();
	}

	auto ReleaseInstaller::install(const std::string& release_id, const std::string& source_directory) -> std::expected<void, std::string>
	{
		auto prepared = stage(release_id, source_directory);
		if (!prepared)
		{
			return prepared;
		}
		return Storage::publish_directory(releases_root(), release_id);
	}

	auto ReleaseInstaller::matches_download(const std::string& release_id, const std::string& source_directory) const -> std::expected<bool, std::string>
	{
		if (!options_.require_verified_download)
		{
			return true;
		}
		auto valid = Storage::validate_release_directory(releases_root(), release_id);
		if (!valid)
		{
			return std::unexpected(valid.error());
		}
		std::error_code error;
		const auto status = std::filesystem::symlink_status(source_directory, error);
		if (error == std::errc::no_such_file_or_directory)
		{
			return std::unexpected(std::format("version '{}' is not downloaded, download it again", release_id));
		}
		if (!std::filesystem::is_directory(status))
		{
			return std::unexpected("invalid download directory");
		}
		auto expected = checksums(source_directory);
		if (!expected)
		{
			return std::unexpected(expected.error());
		}
		auto installed = checksums(release_directory(release_id));
		if (!installed || *installed != *expected)
		{
			return false;
		}
		for (const auto& [name, digest] : *expected)
		{
			auto file = Storage::regular_file(release_directory(release_id), std::string(name));
			if (!file)
			{
				return false;
			}
			auto actual = Release::ReleaseManifest::file_sha256(file->string());
			if (!actual)
			{
				return std::unexpected(actual.error());
			}
			if (*actual != digest.as_string())
			{
				return false;
			}
		}
		return true;
	}

	auto ReleaseInstaller::stage(const std::string& release_id, const std::string& source_directory) -> std::expected<void, std::string>
	{
		if (options_.service_root.empty())
		{
			return std::unexpected("service_root is not configured");
		}

		auto valid = Storage::validate_release_directory(releases_root(), release_id);
		if (!valid)
		{
			return std::unexpected(valid.error());
		}

		std::error_code error;
		if (!std::filesystem::is_directory(std::filesystem::symlink_status(source_directory, error)))
		{
			return std::unexpected(std::format("release '{}' is not downloaded (expected '{}')", release_id, source_directory));
		}

		boost::json::object expected;
		boost::json::object verified_files;
		if (options_.require_verified_download)
		{
			auto verified = checksums(source_directory);
			if (!verified)
			{
				return std::unexpected(verified.error());
			}
			expected = std::move(*verified);
		}
		auto recovered = recover_interrupted();
		if (!recovered)
		{
			return recovered;
		}

		const auto staging = (std::filesystem::path(releases_root()) / (std::string(kStagingPrefix) + release_id)).string();

		auto cleared = Storage::discard_directory(staging);
		if (!cleared)
		{
			return cleared;
		}

		std::filesystem::create_directories(staging, error);
		if (error)
		{
			return std::unexpected(std::format("cannot create staging directory '{}': {}", staging, error.message()));
		}

		auto discard = [&staging](void) -> void
		{
			std::error_code ignored;
			std::filesystem::remove_all(staging, ignored);
		};

		uint32_t copied = 0;
		const std::filesystem::path source(source_directory);

		std::filesystem::recursive_directory_iterator entry(source, std::filesystem::directory_options::none, error);
		if (error)
		{
			discard();

			return std::unexpected(std::format("cannot list '{}': {}", source_directory, error.message()));
		}

		const std::filesystem::recursive_directory_iterator last;
		while (entry != last)
		{
			const auto type = entry->symlink_status(error);
			if (error || (!std::filesystem::is_directory(type) && !std::filesystem::is_regular_file(type)))
			{
				discard();
				return std::unexpected(std::format("release entry '{}' is not a plain file or directory", entry->path().string()));
			}
			const auto relative = std::filesystem::relative(entry->path(), source, error);
			if (error)
			{
				discard();

				return std::unexpected(std::format("cannot resolve '{}': {}", entry->path().string(), error.message()));
			}

			if (has_parent_reference(relative))
			{
				discard();

				return std::unexpected(std::format("release file escapes the install root: '{}'", relative.string()));
			}

			const auto destination = std::filesystem::path(staging) / relative;

			if (options_.require_verified_download && relative == Storage::kChecksumsFile)
			{
				entry.increment(error);
				if (error)
				{
					discard();
					return std::unexpected(std::format("cannot walk '{}': {}", source_directory, error.message()));
				}
				continue;
			}

			if (std::filesystem::is_directory(type))
			{
				std::filesystem::create_directories(destination, error);
			}
			else
			{
				std::filesystem::create_directories(destination.parent_path(), error);
				if (!error)
				{
					std::filesystem::copy_file(entry->path(), destination, std::filesystem::copy_options::none, error);
					if (!error && options_.require_verified_download)
					{
						const auto name = relative.generic_string();
						auto actual = Release::ReleaseManifest::file_sha256(destination.string());
						const auto* digest = expected.if_contains(name);
						if (!actual || !digest || digest->as_string() != *actual)
						{
							discard();
							return std::unexpected(actual ? std::format("unverified or changed file '{}', download the release again", name) : actual.error());
						}
						verified_files[name] = *actual;
						expected.erase(name);
					}
					++copied;
				}
			}

			if (error)
			{
				discard();

				return std::unexpected(std::format("cannot place '{}': {}", relative.string(), error.message()));
			}

			entry.increment(error);
			if (error)
			{
				discard();

				return std::unexpected(std::format("cannot walk '{}': {}", source_directory, error.message()));
			}
		}

		if (copied == 0)
		{
			discard();

			return std::unexpected(std::format("release '{}' has no files to install", release_id));
		}

		if (!expected.empty())
		{
			discard();
			return std::unexpected("downloaded release is incomplete, download it again");
		}
		if (options_.require_verified_download)
		{
			auto recorded = Storage::write_json_object(std::filesystem::path(staging) / Storage::kChecksumsFile, verified_files);
			if (!recorded)
			{
				discard();
				return recorded;
			}
		}
		auto synced = Storage::sync_tree(staging);
		if (!synced)
		{
			discard();
		}
		return synced;
	}

	auto ReleaseInstaller::replace_active(const std::string& release_id, const std::string& request_id) -> std::expected<void, std::string>
	{
		auto current = state();
		if (!current)
		{
			return std::unexpected(current.error());
		}
		if (current->active != release_id || current->replacing_active || release_id.empty())
		{
			return std::unexpected("expected an active release without another replacement in progress");
		}
		std::error_code error;
		const auto installed = std::filesystem::symlink_status(release_directory(release_id), error);
		const bool missing = installed.type() == std::filesystem::file_type::not_found;
		if (!missing && !std::filesystem::is_directory(installed))
		{
			return std::unexpected("cannot inspect the active installation for replacement");
		}
		if (current->pending_readiness || missing)
		{
			ActivationState fallback;
			fallback.active = current->pending_readiness && !current->restoring ? current->previous : current->recovery;
			if (fallback.active == release_id)
			{
				fallback.active.clear();
			}
			if (fallback.active != current->recovery && current->recovery != release_id)
			{
				fallback.recovery = current->recovery;
			}
			fallback.updated_at = utc_now();
			auto detached = write_state(fallback);
			if (!detached)
			{
				return detached;
			}
			refresh_current_link(fallback.active);
			auto published = Storage::publish_directory(releases_root(), release_id);
			if (!published)
			{
				return published;
			}
			return activate(release_id, true, request_id);
		}
		current->request_id = request_id;
		current->pending_readiness = true;
		current->replacing_active = true;
		current->updated_at = utc_now();
		auto saved = write_state(*current);
		if (!saved)
		{
			return saved;
		}
		auto published = Storage::publish_directory(releases_root(), release_id, true);
		if (!published)
		{
			auto restored = rollback(true);
			if (!restored)
			{
				return std::unexpected(std::format("{}; cannot restore saved release: {}", published.error(), restored.error()));
			}
		}
		return published;
	}

	auto ReleaseInstaller::recover_interrupted(void) const -> std::expected<void, std::string>
	{
		auto current = state();
		if (!current)
		{
			return std::unexpected(current.error());
		}
		auto recovered = Storage::recover_directories(releases_root(), protected_releases(*current), current->replacing_active ? current->active : "");
		if (recovered && (!current->active.empty() || !current->updated_at.empty()))
		{
			refresh_current_link(current->active);
		}
		if (!recovered || !current->replacing_active)
		{
			return recovered;
		}
		std::error_code error;
		const auto backup = std::filesystem::path(releases_root()) / (Storage::kRetiredPrefix + current->active);
		if (std::filesystem::is_directory(std::filesystem::symlink_status(backup, error)))
		{
			return {};
		}
		if (error != std::errc::no_such_file_or_directory || !std::filesystem::is_directory(std::filesystem::symlink_status(release_directory(current->active), error)))
		{
			return std::unexpected("cannot confirm the saved installation during recovery");
		}
		current->restoring = true;
		current->replacing_active = false;
		current->request_id.clear();
		return write_state(*current);
	}

	auto ReleaseInstaller::confirm_ready(const std::string& release_id) -> std::expected<void, std::string>
	{
		auto current = state();
		if (!current)
		{
			return std::unexpected(current.error());
		}
		if (current->active != release_id)
		{
			return std::unexpected("active release changed before readiness was confirmed");
		}
		if (!current->pending_readiness)
		{
			return {};
		}
		const bool replaced = current->replacing_active;
		current->pending_readiness = false;
		current->replacing_active = false;
		if (!replaced && !current->restoring)
		{
			current->recovery = current->previous;
		}
		current->restoring = false;
		auto saved = write_state(*current);
		if (saved && replaced)
		{
			std::error_code ignored;
			std::filesystem::remove_all(std::filesystem::path(releases_root()) / (Storage::kRetiredPrefix + release_id), ignored);
		}
		return saved;
	}

	auto ReleaseInstaller::activate(const std::string& release_id, bool pending_readiness, const std::string& request_id) -> std::expected<void, std::string>
	{
		auto valid = Storage::validate_release_directory(releases_root(), release_id);
		if (!valid)
		{
			return std::unexpected(valid.error());
		}

		std::error_code error;
		if (!std::filesystem::is_directory(std::filesystem::symlink_status(release_directory(release_id), error)))
		{
			return std::unexpected(std::format("release '{}' is not installed (expected '{}')", release_id, release_directory(release_id)));
		}

		auto current = state();
		if (!current)
		{
			return std::unexpected(current.error());
		}

		ActivationState next;
		next.active = release_id;
		next.request_id = request_id;
		next.pending_readiness = pending_readiness;
		if (current->restoring)
		{
			next.previous = current->recovery;
		}
		else if (current->active == release_id)
		{
			next.previous = current->pending_readiness ? current->previous : current->recovery;
		}
		else
		{
			next.previous = current->pending_readiness ? current->previous : current->active;
		}
		if (next.previous == release_id)
		{
			next.previous.clear();
		}
		next.recovery = pending_readiness ? current->recovery : next.previous;
		next.updated_at = utc_now();

		auto written = write_state(next);
		if (!written)
		{
			return std::unexpected(written.error());
		}

		refresh_current_link(release_id);

		return {};
	}

	auto ReleaseInstaller::rollback(bool automatic) -> std::expected<std::string, std::string>
	{
		auto current = state();
		if (!current)
		{
			return std::unexpected(current.error());
		}

		if (automatic && current->restoring)
		{
			return std::unexpected("the recovery release has not passed readiness");
		}
		if (automatic && current->replacing_active)
		{
			auto restored = Storage::restore_retired(releases_root(), current->active);
			if (!restored)
			{
				return std::unexpected(restored.error());
			}
			current->restoring = true;
			current->replacing_active = false;
			current->request_id.clear();
			current->updated_at = utc_now();
			auto saved = write_state(*current);
			if (!saved)
			{
				return std::unexpected(saved.error());
			}
			return current->active;
		}
		const auto& target = automatic && !current->pending_readiness ? current->recovery : current->previous;
		if (target.empty() || target == current->active)
		{
			return std::unexpected("no previous release to roll back to");
		}

		std::error_code error;
		if (!std::filesystem::is_directory(std::filesystem::symlink_status(release_directory(target), error)))
		{
			return std::unexpected(std::format("previous release '{}' is no longer installed", target));
		}

		ActivationState next;
		next.active = target;
		next.previous = current->active;
		next.pending_readiness = automatic;
		next.restoring = automatic;
		if (!automatic)
		{
			next.recovery = current->active;
		}
		else if (current->pending_readiness && current->recovery != target && current->recovery != current->active)
		{
			next.recovery = current->recovery;
		}
		next.updated_at = utc_now();

		auto written = write_state(next);
		if (!written)
		{
			return std::unexpected(written.error());
		}

		refresh_current_link(target);

		return target;
	}

	auto ReleaseInstaller::installed(void) const -> std::expected<std::vector<std::string>, std::string>
	{
		std::error_code error;
		if (!std::filesystem::is_directory(releases_root(), error))
		{
			return std::vector<std::string>{};
		}

		std::vector<std::pair<std::filesystem::file_time_type, std::string>> found;

		std::filesystem::directory_iterator entry(releases_root(), error);
		if (error)
		{
			return std::unexpected(std::format("cannot list '{}': {}", releases_root(), error.message()));
		}

		const std::filesystem::directory_iterator last;
		while (entry != last)
		{
			const auto name = entry->path().filename().string();

			if (entry->is_directory(error) && !is_internal_name(name))
			{
				const auto written = std::filesystem::last_write_time(entry->path(), error);
				found.push_back({ error ? std::filesystem::file_time_type{} : written, name });
			}

			entry.increment(error);
			if (error)
			{
				return std::unexpected(std::format("cannot walk '{}': {}", releases_root(), error.message()));
			}
		}

		std::sort(found.begin(), found.end(), [](const auto& left, const auto& right) { return left.first > right.first; });

		std::vector<std::string> names;
		names.reserve(found.size());
		for (const auto& [written, name] : found)
		{
			names.push_back(name);
		}

		return names;
	}

	auto ReleaseInstaller::prune(void) -> std::expected<uint32_t, std::string>
	{
		auto current = state();
		if (!current)
		{
			return std::unexpected(current.error());
		}

		auto releases = installed();
		if (!releases)
		{
			return std::unexpected(releases.error());
		}

		const auto protected_ids = protected_releases(*current);
		const auto keep = (options_.keep_previous_releases < 0) ? 0 : options_.keep_previous_releases;

		uint32_t removed = 0;
		int retained = 0;

		for (const auto& name : releases.value())
		{
			if (protected_ids.contains(name))
			{
				continue;
			}

			if (retained < keep)
			{
				++retained;
				continue;
			}

			std::error_code error;
			std::filesystem::remove_all(release_directory(name), error);
			if (error)
			{
				return std::unexpected(std::format("cannot remove '{}': {}", release_directory(name), error.message()));
			}

			++removed;
		}

		return removed;
	}

	auto ReleaseInstaller::state(void) const -> std::expected<ActivationState, std::string>
	{
		std::error_code error;
		if (!std::filesystem::exists(state_path(), error))
		{
			if (error)
			{
				return std::unexpected(std::format("cannot inspect '{}': {}", state_path(), error.message()));
			}
			return ActivationState{};
		}

		auto parsed = Storage::read_json_object(state_path());
		if (!parsed)
		{
			return std::unexpected(parsed.error().message);
		}

		const auto& root = *parsed;

		ActivationState loaded;
		if (const auto* pending = root.if_contains("pending_readiness"))
		{
			if (!pending->is_bool())
			{
				return std::unexpected("invalid pending_readiness in state.json");
			}
			loaded.pending_readiness = pending->as_bool();
		}
		for (const auto* key : { "active", "previous", "recovery" })
		{
			const auto* value = root.if_contains(key);
			if (!value)
			{
				continue;
			}
			if (!value->is_string())
			{
				return std::unexpected("invalid release_id in state.json");
			}
			const std::string name(value->as_string());
			if (!name.empty() && !validate_release_id(name))
			{
				return std::unexpected("invalid release_id in state.json");
			}
		}
		if (root.contains("active"))
		{
			loaded.active = std::string(root.at("active").as_string());
		}
		if (root.contains("previous"))
		{
			loaded.previous = std::string(root.at("previous").as_string());
		}
		if (root.contains("recovery"))
		{
			loaded.recovery = std::string(root.at("recovery").as_string());
		}
		else if (!loaded.pending_readiness)
		{
			loaded.recovery = loaded.previous;
		}
		if (const auto* request = root.if_contains("request_id"))
		{
			if (!request->is_string())
			{
				return std::unexpected("invalid request_id in state.json");
			}
			loaded.request_id = std::string(request->as_string());
		}
		if (const auto* replacing = root.if_contains("replacing_active"))
		{
			if (!replacing->is_bool() || (replacing->as_bool() && (!loaded.pending_readiness || loaded.active.empty())))
			{
				return std::unexpected("invalid replacing_active in state.json");
			}
			loaded.replacing_active = replacing->as_bool();
		}
		if (const auto* restoring = root.if_contains("restoring"))
		{
			if (!restoring->is_bool() || (restoring->as_bool() && (!loaded.pending_readiness || loaded.active.empty() || loaded.replacing_active)))
			{
				return std::unexpected("invalid restoring in state.json");
			}
			loaded.restoring = restoring->as_bool();
		}
		if (root.contains("updated_at") && root.at("updated_at").is_string())
		{
			loaded.updated_at = std::string(root.at("updated_at").as_string());
		}

		return loaded;
	}

	auto ReleaseInstaller::write_state(const ActivationState& next) const -> std::expected<void, std::string>
	{
		std::error_code error;
		std::filesystem::create_directories(options_.service_root, error);
		if (error)
		{
			return std::unexpected(std::format("cannot create '{}': {}", options_.service_root, error.message()));
		}

		boost::json::object root;
		root["active"] = next.active;
		root["previous"] = next.previous;
		root["recovery"] = next.recovery;
		root["updated_at"] = next.updated_at;
		root["pending_readiness"] = next.pending_readiness;
		root["replacing_active"] = next.replacing_active;
		root["request_id"] = next.request_id;
		root["restoring"] = next.restoring;

		return Storage::write_json_object(state_path(), root);
	}

	auto ReleaseInstaller::current_link(void) const -> std::string { return (std::filesystem::path(options_.service_root) / "current").string(); }

	auto ReleaseInstaller::refresh_current_link(const std::string& release_id) const -> void
	{
		const auto link = std::filesystem::path(current_link());
		const auto target = std::filesystem::path("releases") / release_id;

		std::error_code ignored;
		if (std::filesystem::is_symlink(std::filesystem::symlink_status(link, ignored)))
		{
			if (!release_id.empty() && std::filesystem::read_symlink(link, ignored) == target)
			{
				return;
			}
			std::filesystem::remove(link, ignored);
		}
		if (!release_id.empty())
		{
			std::filesystem::create_directory_symlink(target, link, ignored);
		}
	}
}
