#include "DeploymentEngine.h"

#include "HealthChecker.h"
#include "FileSync.h"
#include "JsonFile.h"
#include "ReleasePath.h"
#include "NetworkProbe.h"
#include "ProcessIdentity.h"
#include "ProcessProbe.h"

#include <boost/json.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <thread>

namespace Deploy
{
	DeploymentEngine::DeploymentEngine(std::shared_ptr<Install::ReleaseInstaller> installer,
									   std::shared_ptr<Process::IProcessSupervisor> supervisor,
									   const ServiceSpec& service,
									   const Health::HealthCheckSpec& health)
		: installer_(std::move(installer)), supervisor_(std::move(supervisor)), service_(service), health_(health), instance_(std::nullopt), last_detail_()
	{
	}

	auto DeploymentEngine::last_detail(void) const -> std::string { return last_detail_; }

	auto DeploymentEngine::running(void) -> bool
	{
		if (instance_ == std::nullopt || supervisor_ == nullptr)
		{
			return false;
		}

		auto status = supervisor_->status(process_handle());

		return status && status.value().state == Process::ProcessState::Running;
	}

	auto DeploymentEngine::watchdog(std::chrono::steady_clock::time_point now) -> std::expected<std::string, std::string>
	{
		if (!instance_ && !restart_pending_)
		{
			return std::string{};
		}
		while (!restarts_.empty() && now - restarts_.front() >= std::chrono::seconds(60))
		{
			restarts_.pop_front();
		}
		if (restarts_.empty())
		{
			watchdog_reverted_ = false;
		}
		if (instance_)
		{
			auto status = supervisor_->status(process_handle());
			if (!status)
			{
				return std::unexpected(status.error());
			}
			if (status->state == Process::ProcessState::Running)
			{
				restart_pending_ = false;
				return std::string{};
			}
			if (status->state != Process::ProcessState::Exited && status->state != Process::ProcessState::Signaled)
			{
				return std::unexpected("cannot determine the running service status");
			}
		}

		if (restarts_.size() >= 3)
		{
			restart_pending_ = false;
			if (watchdog_reverted_)
			{
				auto stopped = stop();
				return std::unexpected(stopped ? "watchdog stopped restarting: both releases failed" : stopped.error());
			}
			watchdog_reverted_ = true;
			restarts_.clear();
			restarts_.push_back(now);
			auto previous = restore_previous();
			if (!previous)
			{
				return std::unexpected(std::format("watchdog could not recover a crash loop: {}", previous.error()));
			}
			return std::format("watchdog rolled back to '{}' after repeated exits", *previous);
		}

		restarts_.push_back(now);
		auto restarted = restart();
		if (!restarted)
		{
			restart_pending_ = !instance_;
			return std::unexpected(restarted.error());
		}
		restart_pending_ = false;
		return std::format("watchdog {}", last_detail_);
	}

	auto DeploymentEngine::apply(const std::string& release_id, const std::string& source_directory, const std::string& request_id) -> std::expected<void, std::string>
	{
		return switch_release(release_id, source_directory, request_id);
	}

	auto DeploymentEngine::rollback_to(const std::string& release_id, const std::string& request_id) -> std::expected<void, std::string>
	{
		return switch_release(release_id, std::nullopt, request_id);
	}

	auto DeploymentEngine::switch_release(const std::string& release_id, const std::optional<std::string>& source, const std::string& request_id)
		-> std::expected<void, std::string>
	{
		if (installer_ == nullptr || supervisor_ == nullptr)
		{
			return std::unexpected("deployment engine is not configured");
		}

		auto executable_valid = validate_service_executable();
		if (!executable_valid)
		{
			return executable_valid;
		}

		auto valid = Storage::validate_release_directory(std::filesystem::path(installer_->options().service_root) / "releases", release_id);
		if (!valid)
		{
			return valid;
		}
		auto before = installer_->state();
		if (!before)
		{
			return std::unexpected(before.error());
		}

		if (!instance_)
		{
			auto resumed = resume(before->active);
			if (!resumed)
			{
				return resumed;
			}
		}

		if (before->restoring && (running() || (stop() && launch(before->active))) && await_ready())
		{
			auto confirmed = installer_->confirm_ready(before->active);
			if (!confirmed)
			{
				return std::unexpected(std::format("cannot persist readiness of '{}': {}", before->active, confirmed.error()));
			}
			service_.on_stage("ready", before->active);
			before = installer_->state();
			if (!before)
			{
				return std::unexpected(before.error());
			}
		}

		std::error_code error;
		const auto installed = std::filesystem::is_directory(std::filesystem::symlink_status(installer_->release_directory(release_id), error));
		const bool replacing_active = source && before->active == release_id;
		if (installed && before->active == release_id && instance_)
		{
			auto status = supervisor_->status(process_handle());
			if (!status)
			{
				return std::unexpected(status.error());
			}
			if (status->state == Process::ProcessState::Unknown)
			{
				return std::unexpected("cannot confirm the active process status");
			}
			const auto unchanged = source ? installer_->matches_download(release_id, *source) : std::expected<bool, std::string>(true);
			if (!unchanged)
			{
				return std::unexpected(unchanged.error());
			}
			if (*unchanged && status->state == Process::ProcessState::Running)
			{
				auto ready = before->pending_readiness ? complete_activation(release_id, before->restoring) : await_ready();
				if (!ready)
				{
					return std::unexpected(std::format("active release '{}' is not ready: {}", release_id, ready.error()));
				}

				last_detail_ = std::format("release '{}' is already active and ready", release_id);
				return {};
			}
		}

		if (before->replacing_active)
		{
			return std::unexpected(std::format("replacement of '{}' is awaiting readiness, retry it or restart the agent before switching releases", before->active));
		}

		if (source && !std::filesystem::is_directory(*source, error))
		{
			return std::unexpected(std::format("version '{}' is not downloaded (expected '{}')", release_id, *source));
		}
		if (!source && !installed)
		{
			return std::unexpected(std::format("cannot roll back to '{}': it is not installed", release_id));
		}

		const bool needed_for_recovery = before->recovery == release_id || (before->pending_readiness && !before->restoring && before->previous == release_id);
		const bool uses_installed = !source || (installed && !replacing_active && needed_for_recovery);
		auto stoppable = validate_before_stop(uses_installed ? installer_->release_directory(release_id) : *source, true);
		if (!stoppable)
		{
			return stoppable;
		}

		if (source)
		{
			if (installer_->options().require_verified_download)
			{
				auto program = Storage::regular_file(*source, service_.executable);
				if (!program)
				{
					return std::unexpected(program.error());
				}
			}
			if (!replacing_active && needed_for_recovery)
			{
				auto unchanged = installer_->matches_download(release_id, *source);
				if (!unchanged)
				{
					return std::unexpected(unchanged.error());
				}
				if (!installed || !*unchanged)
				{
					return std::unexpected(std::format("cannot overwrite recovery release '{}', use a new release_id", release_id));
				}
			}
			else
			{
				service_.on_stage("install", release_id);
				auto staged = replacing_active ? installer_->stage(release_id, *source) : installer_->install(release_id, *source);
				if (!staged)
				{
					return staged;
				}
			}
		}

		service_.on_stage("stop", release_id);
		auto stopped = stop();
		if (!stopped)
		{
			return std::unexpected(std::format("cannot stop the running service: {}", stopped.error()));
		}

		service_.on_stage("activate", release_id);
		std::expected<void, std::string> activated;
		if (replacing_active)
		{
			activated = installer_->replace_active(release_id, request_id);
		}
		else
		{
			activated = installer_->activate(release_id, true, request_id);
		}
		if (!activated)
		{
			auto visible = installer_->state();
			if (!visible)
			{
				return std::unexpected(std::format("cannot activate '{}': {} (cannot check state: {})", release_id, activated.error(), visible.error()));
			}
			if (visible->active != before->active && visible->pending_readiness)
			{
				return recover(std::format("cannot commit activation of '{}': {}", release_id, activated.error()));
			}
			auto restored = start_active();
			if (restored)
			{
				restored = await_ready();
			}

			return std::unexpected(std::format("cannot activate '{}': {} ({})", release_id, activated.error(),
											   restored ? "previous release restarted" : std::format("previous release did not restart: {}", restored.error())));
		}

		auto completed = complete_activation(release_id);
		if (!completed)
		{
			return completed;
		}

		restarts_.clear();
		restart_pending_ = false;
		watchdog_reverted_ = false;
		if (source)
		{
			auto pruned = installer_->prune();
			last_detail_ = std::format("applied release '{}'{}", release_id,
									   pruned ? std::format(" (pruned {} old release(s))", *pruned) : std::format(" (prune failed: {})", pruned.error()));
		}
		else
		{
			last_detail_ = std::format("rolled back to release '{}'", release_id);
		}

		return {};
	}

	auto DeploymentEngine::confirm_redelivery(const std::string& release_id, const std::string& request_id) -> std::expected<void, std::string>
	{
		if (!installer_ || request_id.empty())
		{
			return std::unexpected("no recorded deployment request");
		}
		const auto current = installer_->state();
		if (!current)
		{
			return std::unexpected(current.error());
		}
		if (current->request_id != request_id || current->active != release_id || current->pending_readiness || !running())
		{
			return std::unexpected("the interrupted deployment cannot be confirmed");
		}
		return await_ready();
	}

	auto DeploymentEngine::start_active(void) -> std::expected<void, std::string>
	{
		if (installer_ == nullptr || supervisor_ == nullptr)
		{
			return std::unexpected("deployment engine is not configured");
		}

		auto recovered = installer_->recover_interrupted();
		if (!recovered)
		{
			return recovered;
		}

		auto current = installer_->state();
		if (!current)
		{
			return std::unexpected(current.error());
		}

		if (current.value().active.empty())
		{
			return std::unexpected(kNoActiveRelease);
		}

		auto resumed = resume(current.value().active);
		if (!resumed)
		{
			return std::unexpected(resumed.error());
		}

		if (current->pending_readiness)
		{
			return complete_activation(current->active, current->restoring);
		}
		if (instance_)
		{
			return {};
		}
		return launch(current->active);
	}

	auto DeploymentEngine::complete_activation(const std::string& release_id, bool restoring) -> std::expected<void, std::string>
	{
		auto checkable = Health::NetworkProbe::validate(health_);
		if (!checkable && running())
		{
			return checkable;
		}

		if (!instance_)
		{
			auto launched = launch(release_id);
			if (!launched)
			{
				if (restoring)
				{
					return std::unexpected(std::format("rolled back to '{}' but it did not start: {}", release_id, launched.error()));
				}
				return recover(std::format("cannot start '{}': {}", release_id, launched.error()));
			}
		}

		auto ready = await_ready();
		if (!ready)
		{
			if (restoring)
			{
				auto halted = stop();
				return std::unexpected(std::format("rolled back to '{}' but recovery did not become ready: {}{}", release_id, ready.error(),
												   halted ? "" : std::format(" (stop failed: {})", halted.error())));
			}
			return recover(std::format("'{}' did not become ready: {}", release_id, ready.error()));
		}
		auto confirmed = installer_->confirm_ready(release_id);
		if (!confirmed)
		{
			return std::unexpected(std::format("cannot persist readiness of '{}': {}", release_id, confirmed.error()));
		}
		service_.on_stage("ready", release_id);
		return {};
	}

	auto DeploymentEngine::resume(const std::string& release_id) -> std::expected<void, std::string>
	{
		auto recorded = record();
		if (!recorded)
		{
			return std::unexpected(recorded.error());
		}

		if (recorded.value().process_id <= 0)
		{
			return {};
		}

#ifndef _WIN32
		auto identity = Process::boot_identity();
		if (!identity)
		{
			return std::unexpected(identity.error());
		}

		if (identity.value() != recorded.value().boot_identity)
		{
			last_detail_ = std::format("the recorded instance of '{}' belongs to an earlier boot", recorded.value().release_id);

			return clear_record();
		}

#endif
		const Process::ProcessHandle instance{ recorded.value().process_id, recorded.value().start_token };
		auto taken = supervisor_->adopt(instance);
		if (!taken && taken.error() == Process::kRecordedDescendantsLeft)
		{
			auto cleaned = supervisor_->stop(instance, service_.stop_timeout);
			if (!cleaned)
			{
				return std::unexpected(std::format("cannot stop the remaining processes of '{}': {}", recorded->release_id, cleaned.error()));
			}
			last_detail_ = std::format("the recorded instance of '{}' is gone and its remaining processes were stopped", recorded->release_id);

			return clear_record();
		}
		if (!taken)
		{
			if (taken.error() != Process::kRecordedProcessGone)
			{
				return std::unexpected(std::format("cannot verify the recorded instance of '{}': {}", recorded->release_id, taken.error()));
			}
			last_detail_ = std::format("the recorded instance of '{}' is gone: {}", recorded.value().release_id, taken.error());

			return clear_record();
		}

		instance_ = *recorded;

		if (recorded.value().release_id == release_id && !recorded->stopping)
		{
			last_detail_ = std::format("adopted the running instance of '{}' (pid {})", release_id, taken.value().id);

			return {};
		}

		auto stopped = stop();
		if (!stopped)
		{
			instance_.reset();
			return std::unexpected(std::format("cannot stop the adopted instance of '{}': {}", recorded.value().release_id, stopped.error()));
		}

		last_detail_ = std::format("stopped the adopted instance of '{}' before starting '{}'", recorded.value().release_id, release_id);

		return {};
	}

	auto DeploymentEngine::stop(void) -> std::expected<void, std::string>
	{
		if (instance_ == std::nullopt)
		{
			return {};
		}

		auto previous = checked_record();
		if (!previous)
		{
			return std::unexpected(previous.error());
		}
		if (previous->process_id == 0)
		{
			auto status = supervisor_->status(process_handle());
			if (!status || status->state == Process::ProcessState::Unknown)
			{
				return std::unexpected(status ? "cannot confirm the running instance" : status.error());
			}
			if (status->state == Process::ProcessState::Running)
			{
				*previous = *instance_;
			}
		}

		const bool mark = previous->process_id > 0 && !previous->stopping;
		auto failed = [&](const std::string& reason) -> std::expected<void, std::string>
		{
			if (mark)
			{
				auto current = checked_record();
				if (!current)
				{
					return std::unexpected(std::format("{} (cannot verify the stop marker: {})", reason, current.error()));
				}
				if (current->stopping || current->process_id == 0)
				{
					auto reverted = write_record(*previous);
					if (!reverted)
					{
						return std::unexpected(std::format("{} (cannot undo the stop marker: {})", reason, reverted.error()));
					}
				}
			}
			return std::unexpected(reason);
		};
		if (mark)
		{
			auto marker = *previous;
			marker.stopping = true;
			auto written = write_record(marker);
			if (!written)
			{
				return failed(std::format("cannot record the stop: {}", written.error()));
			}
		}
		auto stopped = supervisor_->stop(process_handle(), service_.stop_timeout);
		if (!stopped)
		{
			return failed(stopped.error());
		}

		instance_ = std::nullopt;

		return clear_record();
	}

	auto DeploymentEngine::validate_service_executable(void) const -> std::expected<void, std::string>
	{
		if (service_.executable.empty())
		{
			return std::unexpected("service.executable is not configured — the agent does not know what to run");
		}

		return Storage::validate_relative_path(service_.executable, "service.executable");
	}

	auto DeploymentEngine::validate_working_directory(const std::string& release_root) const -> std::expected<void, std::string>
	{
		if (service_.working_directory.empty())
		{
			return {};
		}

		std::error_code error;
		std::filesystem::path directory(service_.working_directory);
		const std::filesystem::path link(installer_->current_link());
		const auto inside = directory.lexically_normal().lexically_relative(link.lexically_normal());
		const bool follows_switch = !release_root.empty() && !inside.empty() && *inside.begin() != ".." && std::filesystem::is_symlink(link, error);
		if (follows_switch)
		{
			directory = release_root / inside;
		}
		if (std::filesystem::is_directory(directory / ".", error))
		{
			return {};
		}

		const auto reason = error ? error.message() : "it is not a directory";

		return std::unexpected(std::format("service.working_directory '{}' cannot be used: {}{}", service_.working_directory, reason,
										   follows_switch ? std::format(" in '{}'", release_root) : ""));
	}

	auto DeploymentEngine::validate_before_stop(const std::string& release_root, bool switches_release) -> std::expected<void, std::string>
	{
		if (!running())
		{
			return {};
		}

		auto checkable = Health::NetworkProbe::validate(health_);
		if (!checkable)
		{
			return checkable;
		}

		auto program = Storage::regular_file(release_root, service_.executable);
		if (!program)
		{
			return std::unexpected(std::format("service.executable cannot be used in '{}': {}", release_root, program.error()));
		}

		return validate_working_directory(switches_release ? release_root : std::string());
	}

	auto DeploymentEngine::active_release_directory(void) const -> std::expected<std::string, std::string>
	{
		if (installer_ == nullptr)
		{
			return std::unexpected("deployment engine is not configured");
		}

		auto current = installer_->state();
		if (!current)
		{
			return std::unexpected(current.error());
		}

		if (current.value().active.empty())
		{
			return std::unexpected(kNoActiveRelease);
		}

		return installer_->release_directory(current.value().active);
	}

	auto DeploymentEngine::restart(void) -> std::expected<void, std::string>
	{
		if (installer_ == nullptr || supervisor_ == nullptr)
		{
			return std::unexpected("deployment engine is not configured");
		}

		auto executable_valid = validate_service_executable();
		if (!executable_valid)
		{
			return std::unexpected(executable_valid.error());
		}

		auto current = installer_->state();
		if (!current)
		{
			return std::unexpected(current.error());
		}

		if (current.value().active.empty())
		{
			return std::unexpected(kNoActiveRelease);
		}

		if (current->replacing_active)
		{
			auto recovered = installer_->recover_interrupted();
			if (!recovered)
			{
				return recovered;
			}
		}

		const auto& release_id = current.value().active;
		if (!instance_)
		{
			auto resumed = resume(release_id);
			if (!resumed)
			{
				return resumed;
			}
		}

		auto stoppable = validate_before_stop(installer_->release_directory(release_id), false);
		if (!stoppable)
		{
			return stoppable;
		}

		service_.on_stage("stop", release_id);
		auto stopped = stop();
		if (!stopped)
		{
			return std::unexpected(std::format("cannot stop the running service: {}", stopped.error()));
		}

		auto launched = launch(release_id);
		if (!launched)
		{
			return std::unexpected(std::format("'{}' did not restart: {}", release_id, launched.error()));
		}

		auto ready = await_ready();
		if (!ready)
		{
			return std::unexpected(std::format("'{}' restarted but did not become ready: {}", release_id, ready.error()));
		}

		if (current->pending_readiness)
		{
			auto confirmed = installer_->confirm_ready(release_id);
			if (!confirmed)
			{
				return std::unexpected(confirmed.error());
			}
		}

		last_detail_ = std::format("restarted release '{}'", release_id);

		return {};
	}

	auto DeploymentEngine::launch(const std::string& release_id) -> std::expected<void, std::string>
	{
		auto executable_valid = validate_service_executable();
		if (!executable_valid)
		{
			return std::unexpected(executable_valid.error());
		}

		auto directory_valid = validate_working_directory();
		if (!directory_valid)
		{
			return directory_valid;
		}

		std::error_code error;
		const auto release_root = std::filesystem::absolute(installer_->release_directory(release_id), error);
		if (error)
		{
			return std::unexpected(std::format("cannot resolve release directory '{}': {}", release_id, error.message()));
		}

		auto resolved = Storage::regular_file(release_root, service_.executable);
		if (!resolved)
		{
			return std::unexpected(resolved.error());
		}
		const auto& executable = *resolved;

#ifndef _WIN32
		const auto mode = std::filesystem::status(executable, error).permissions();
		if (!error && (mode & std::filesystem::perms::owner_exec) == std::filesystem::perms::none)
		{
			std::filesystem::permissions(executable, mode | std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec, error);
			if (error)
			{
				return std::unexpected(std::format("cannot make '{}' executable: {}", service_.executable, error.message()));
			}
		}

#endif
		error.clear();

		Process::ProcessStartOptions options;
		options.executable_path = executable.string();
		options.arguments = service_.arguments;
		const auto working_directory = service_.working_directory.empty() ? release_root : std::filesystem::absolute(service_.working_directory, error);
		if (error)
		{
			return std::unexpected(std::format("cannot resolve working directory '{}': {}", service_.working_directory, error.message()));
		}
		options.working_directory = working_directory.string();

		auto identity = Process::boot_identity();
		if (!identity)
		{
			return std::unexpected(identity.error());
		}

		options.unset_environment = { "AWS_ACCESS_KEY_ID",
									  "AWS_SECRET_ACCESS_KEY",
									  "AWS_SESSION_TOKEN",
									  "AWS_SECURITY_TOKEN",
									  "AWS_SHARED_CREDENTIALS_FILE",
									  "AWS_CONFIG_FILE",
									  "AWS_PROFILE",
									  "AWS_DEFAULT_PROFILE",
									  "AWS_WEB_IDENTITY_TOKEN_FILE",
									  "AWS_ROLE_ARN",
									  "AWS_CONTAINER_CREDENTIALS_RELATIVE_URI",
									  "AWS_CONTAINER_CREDENTIALS_FULL_URI",
									  "AWS_CONTAINER_AUTHORIZATION_TOKEN",
									  "AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE" };
		bool published = false;
		options.before_exec = [&](const Process::ProcessHandle& child) -> std::expected<void, std::string>
		{
			auto written = write_record(RuntimeRecord{ release_id, child.id, child.start_token, *identity });
			if (!written)
			{
				return std::unexpected(std::format("cannot record the running instance of '{}': {}", release_id, written.error()));
			}
			published = true;
			return {};
		};
		service_.on_stage("launch", release_id);
		auto started = supervisor_->start(options);
		if (!started)
		{
			if (published)
			{
				auto cleared = clear_record();
				if (!cleared)
				{
					return std::unexpected(std::format("{} ({})", started.error(), cleared.error()));
				}
			}
			return std::unexpected(started.error());
		}

		instance_ = RuntimeRecord{ release_id, started->id, started->start_token, *identity };

		return {};
	}

	auto DeploymentEngine::record_path(void) const -> std::string { return (std::filesystem::path(installer_->options().service_root) / "runtime.json").string(); }

	auto DeploymentEngine::record(void) -> std::expected<RuntimeRecord, std::string>
	{
		std::error_code error;
		if (!std::filesystem::exists(record_path(), error))
		{
			if (error)
			{
				return std::unexpected(std::format("cannot inspect runtime state: {}", error.message()));
			}
			return RuntimeRecord{};
		}

		auto parsed = Storage::read_json_object(record_path());
		if (!parsed)
		{
			if (!parsed.error().invalid_document)
			{
				return std::unexpected(parsed.error().message);
			}
			return unreadable_record(parsed.error().message);
		}
		const auto& root = *parsed;

		RuntimeRecord loaded;
		if (root.contains("release_id") && root.at("release_id").is_string())
		{
			loaded.release_id = std::string(root.at("release_id").as_string());
		}

		if (root.contains("process_id") && root.at("process_id").is_int64())
		{
			loaded.process_id = root.at("process_id").as_int64();
		}

		if (root.contains("start_token") && root.at("start_token").is_int64())
		{
			loaded.start_token = static_cast<uint64_t>(root.at("start_token").as_int64());
		}

		if (root.contains("boot_identity") && root.at("boot_identity").is_string())
		{
			loaded.boot_identity = std::string(root.at("boot_identity").as_string());
		}

		if (root.contains("stopping") && root.at("stopping").is_bool())
		{
			loaded.stopping = root.at("stopping").as_bool();
		}

		return loaded;
	}

	auto DeploymentEngine::unreadable_record(const std::string& reason) -> std::expected<RuntimeRecord, std::string>
	{
		last_detail_ = reason;

		auto cleared = clear_record();
		if (!cleared)
		{
			return std::unexpected(std::format("{} and {}", reason, cleared.error()));
		}

		return RuntimeRecord{};
	}

	auto DeploymentEngine::write_record(const RuntimeRecord& next) const -> std::expected<void, std::string>
	{
		boost::json::object root;
		root["release_id"] = next.release_id;
		root["process_id"] = next.process_id;
		root["start_token"] = static_cast<int64_t>(next.start_token);
		root["boot_identity"] = next.boot_identity;
		root["stopping"] = next.stopping;

		return Storage::write_json_object(record_path(), root);
	}

	auto DeploymentEngine::clear_record(void) const -> std::expected<void, std::string>
	{
		std::error_code error;
		const auto removed = std::filesystem::remove(record_path(), error);
		if (error)
		{
			return std::unexpected(std::format("cannot remove '{}': {}", record_path(), error.message()));
		}

		if (removed)
		{
			return Storage::sync_directory(installer_->options().service_root);
		}
		return {};
	}

	auto DeploymentEngine::process_handle(void) const -> Process::ProcessHandle { return { instance_->process_id, instance_->start_token }; }

	auto DeploymentEngine::checked_record(void) -> std::expected<RuntimeRecord, std::string>
	{
		auto recorded = record();
		if (recorded && recorded->process_id != 0
			&& (recorded->process_id != instance_->process_id || recorded->start_token != instance_->start_token || recorded->boot_identity != instance_->boot_identity
				|| recorded->release_id != instance_->release_id))
		{
			return std::unexpected("the runtime record belongs to a different instance");
		}
		return recorded;
	}

	auto DeploymentEngine::make_probe(std::chrono::steady_clock::time_point deadline) -> std::shared_ptr<Health::IHealthProbe>
	{
		if (health_.kind == Health::CheckKind::Process)
		{
			if (instance_ == std::nullopt)
			{
				return nullptr;
			}

			return std::make_shared<Health::ProcessProbe>(supervisor_, process_handle());
		}

		return std::make_shared<Health::NetworkProbe>(health_, deadline);
	}

	auto DeploymentEngine::await_ready(void) -> std::expected<void, std::string>
	{
		const auto deadline = std::chrono::steady_clock::now() + service_.startup_timeout;
		auto probe = make_probe(deadline);
		if (probe == nullptr)
		{
			return std::unexpected("cannot build a health probe for the started process");
		}

		auto spec = health_;
		spec.purpose = Health::CheckPurpose::Readiness;

		Health::HealthChecker checker(spec, probe);

		while (std::chrono::steady_clock::now() < deadline)
		{
			const auto state = checker.evaluate();
			if (std::chrono::steady_clock::now() >= deadline)
			{
				break;
			}
			if (state == Health::HealthState::Healthy)
			{
				if (!running())
				{
					return std::unexpected("the service exited before readiness was confirmed");
				}
				if (std::chrono::steady_clock::now() >= deadline)
				{
					break;
				}
				return {};
			}

			if (state == Health::HealthState::Unhealthy)
			{
				return std::unexpected(checker.last_error().value_or("health check failed"));
			}

			std::this_thread::sleep_until(std::min(deadline, std::chrono::steady_clock::now() + spec.interval));
		}

		return std::unexpected(
			std::format("readiness not confirmed within {}s: {}", service_.startup_timeout.count(), checker.last_error().value_or("no successful probe")));
	}

	auto DeploymentEngine::restore_previous(void) -> std::expected<std::string, std::string>
	{
		auto stopped = stop();
		if (!stopped)
		{
			return std::unexpected(std::format("the failed release did not stop: {}", stopped.error()));
		}

		auto reverted = installer_->rollback(true);
		if (!reverted)
		{
			return std::unexpected(std::format("no rollback target exists: {}", reverted.error()));
		}

		service_.on_stage("restore", *reverted);
		auto completed = complete_activation(*reverted, true);
		if (!completed)
		{
			return std::unexpected(completed.error());
		}

		return *reverted;
	}

	auto DeploymentEngine::recover(const std::string& reason) -> std::expected<void, std::string>
	{
		auto reverted = restore_previous();
		if (!reverted)
		{
			return std::unexpected(std::format("{}; {}", reason, reverted.error()));
		}
		last_detail_ = std::format("{}; rolled back to '{}' and confirmed readiness", reason, *reverted);

		return std::unexpected(last_detail_);
	}
}
