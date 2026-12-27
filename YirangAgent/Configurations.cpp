#include "Configurations.h"
#include "AgentStorage.h"

#include "ConfigurationReader.h"
#include "Converter.h"
#include "File.h"
#include "Logger.h"

#include <boost/json.hpp>

#include <algorithm>
#include <filesystem>
#include <format>

using namespace Utilities;

namespace YirangAgent
{
	Configurations::Configurations(const ArgumentParser& arguments, const std::string& config_file_name)
		: root_path_("")
		, config_path_("")
		, main_title_("yirang-agent")
		, write_file_log_((int)LogTypes::Information)
		, write_console_log_((int)LogTypes::Information)
		, write_interval_(1000)
		, log_root_path_("")
		, device_id_("")
		, group_("")
		, queue_url_("")
		, result_queue_url_("")
		, poll_wait_seconds_(20)
		, visibility_timeout_seconds_(300)
		, version_root_("")
		, service_root_("")
		, keep_previous_releases_(2)
		, s3_bucket_("")
		, s3_region_("us-east-1")
		, s3_endpoint_("")
		, allow_insecure_tls_(false)
		, queue_region_("")
		, queue_endpoint_("")
		, service_executable_("")
		, service_arguments_()
		, service_working_directory_("")
		, stop_timeout_seconds_(30)
		, startup_timeout_seconds_(60)
		, watchdog_enabled_(false)
		, health_kind_("process")
		, health_host_("127.0.0.1")
		, health_port_(0)
		, health_path_("/")
		, health_expected_status_(200)
		, health_timeout_ms_(2000)
		, health_interval_ms_(1000)
		, health_success_threshold_(2)
		, health_failure_threshold_(3)
	{
		root_path_ = arguments.program_folder();

		auto config_path = arguments.to_string("--config_path");
		if (config_path != std::nullopt)
		{
			config_path_ = config_path.value();
		}
		else
		{
			config_path_ = (std::filesystem::path(root_path_) / config_file_name).string();
		}

		load();
		parse(arguments);
		validate_configuration();
	}

	auto Configurations::resolve_service_paths(void) -> void
	{
		const auto base = std::filesystem::path(config_path_).parent_path();
		for (auto* value : { &log_root_path_, &version_root_, &service_root_ })
		{
			if (!value->empty() && !std::filesystem::path(*value).has_root_path())
			{
				*value = (base / *value).lexically_normal().string();
			}
		}
	}

	auto Configurations::root_path(void) const -> std::string { return root_path_; }

	auto Configurations::main_title(void) const -> std::string { return main_title_; }

	auto Configurations::write_file_log(void) const -> LogTypes { return (LogTypes)write_file_log_; }

	auto Configurations::write_console_log(void) const -> LogTypes { return (LogTypes)write_console_log_; }

	auto Configurations::write_interval(void) const -> uint16_t { return (uint16_t)write_interval_; }

	auto Configurations::log_root_path(void) const -> std::string { return log_root_path_; }

	auto Configurations::device_id(void) const -> std::string { return device_id_; }

	auto Configurations::group(void) const -> std::string { return group_; }

	auto Configurations::queue_url(void) const -> std::string { return queue_url_; }

	auto Configurations::result_queue_url(void) const -> std::string { return result_queue_url_; }

	auto Configurations::visibility_timeout_seconds(void) const -> int { return visibility_timeout_seconds_; }
	auto Configurations::poll_wait_seconds(void) const -> int { return poll_wait_seconds_; }

	auto Configurations::version_root(void) const -> std::string { return version_root_; }

	auto Configurations::service_root(void) const -> std::string { return service_root_; }

	auto Configurations::keep_previous_releases(void) const -> int { return keep_previous_releases_; }

	auto Configurations::s3_bucket(void) const -> std::string { return s3_bucket_; }

	auto Configurations::s3_region(void) const -> std::string { return s3_region_; }

	auto Configurations::s3_endpoint(void) const -> std::string { return s3_endpoint_; }

	auto Configurations::allow_insecure_tls(void) const -> bool { return allow_insecure_tls_; }

	auto Configurations::queue_region(void) const -> std::string { return queue_region_; }

	auto Configurations::queue_endpoint(void) const -> std::string { return queue_endpoint_; }

	auto Configurations::service_executable(void) const -> std::string { return service_executable_; }

	auto Configurations::service_arguments(void) const -> std::vector<std::string> { return service_arguments_; }

	auto Configurations::service_working_directory(void) const -> std::string { return service_working_directory_; }

	auto Configurations::stop_timeout_seconds(void) const -> int { return stop_timeout_seconds_; }

	auto Configurations::watchdog_enabled(void) const -> bool { return watchdog_enabled_; }

	auto Configurations::startup_timeout_seconds(void) const -> int { return startup_timeout_seconds_; }

	auto Configurations::health_kind(void) const -> std::string { return health_kind_; }

	auto Configurations::health_host(void) const -> std::string { return health_host_; }

	auto Configurations::health_port(void) const -> int { return health_port_; }

	auto Configurations::health_path(void) const -> std::string { return health_path_; }

	auto Configurations::health_expected_status(void) const -> int { return health_expected_status_; }

	auto Configurations::health_timeout_ms(void) const -> int { return health_timeout_ms_; }

	auto Configurations::health_interval_ms(void) const -> int { return health_interval_ms_; }

	auto Configurations::health_success_threshold(void) const -> int { return health_success_threshold_; }

	auto Configurations::health_failure_threshold(void) const -> int { return health_failure_threshold_; }

	auto Configurations::validate_required(void) const -> std::expected<void, std::string>
	{
		if (!loaded_)
		{
			return loaded_;
		}

		auto valid = validate_values();
		if (!valid && !load_warning_.empty())
		{
			return std::unexpected(std::format("{} ({})", valid.error(), load_warning_));
		}

		return valid;
	}

	auto Configurations::validate_values(void) const -> std::expected<void, std::string>
	{
		if (device_id_.empty())
		{
			return std::unexpected("device_id is required");
		}

		if (queue_url_.empty())
		{
			return std::unexpected("queue_url is required");
		}

		if (s3_bucket_.empty())
		{
			return std::unexpected("s3_bucket is required");
		}

		if (!result_queue_url_.empty() && result_queue_url_ == queue_url_)
		{
			return std::unexpected("result_queue_url must not be the same as queue_url");
		}

		return validate_storage_paths(version_root_, service_root_);
	}

	auto Configurations::load(void) -> void
	{
		File source;
		std::error_code error;
		std::expected<void, std::string> opened;
		if (!std::filesystem::exists(config_path_, error))
		{
			opened = std::unexpected(error ? error.message() : "no such file");
		}
		else if (std::filesystem::is_directory(config_path_, error))
		{
			opened = std::unexpected("is a directory");
		}
		else
		{
			try
			{
				opened = source.open(config_path_, std::ios::in | std::ios::binary, std::locale::classic());
			}
			catch (const std::exception& exception)
			{
				opened = std::unexpected(exception.what());
			}
		}
		if (!opened)
		{
			load_warning_ = std::format("cannot open configuration file '{}': {}", config_path_, opened.error());
			Logger::handle().write(LogTypes::Warning, load_warning_);
			return;
		}

		auto source_data = source.read_bytes();
		if (!source_data)
		{
			loaded_ = std::unexpected(std::format("cannot read configuration file: {}", source_data.error()));
			return;
		}

		boost::json::value parsed_value;
		try
		{
			parsed_value = boost::json::parse(Converter::to_string(source_data.value()));
		}
		catch (const std::exception& exception)
		{
			loaded_ = std::unexpected(std::format("cannot parse configuration file: {}", exception.what()));
			return;
		}

		if (!parsed_value.is_object())
		{
			loaded_ = std::unexpected("configuration root is not a JSON object");
			return;
		}

		Storage::ConfigurationReader reader(parsed_value.as_object());
		reader.read("main_title", main_title_);
		reader.read("write_file_log", write_file_log_);
		reader.read("write_console_log", write_console_log_);
		reader.read("write_interval", write_interval_);
		reader.read("log_root_path", log_root_path_);
		reader.read("device_id", device_id_);
		reader.read("group", group_);
		reader.read("queue_url", queue_url_);
		reader.read("result_queue_url", result_queue_url_);
		reader.read("poll_wait_seconds", poll_wait_seconds_);
		reader.read("visibility_timeout_seconds", visibility_timeout_seconds_);
		reader.read("version_root", version_root_);
		reader.read("service_root", service_root_);
		reader.read("keep_previous_releases", keep_previous_releases_);
		reader.read("s3_bucket", s3_bucket_);
		reader.read("s3_region", s3_region_);
		reader.read("s3_endpoint", s3_endpoint_);
		reader.read("queue_region", queue_region_);
		reader.read("queue_endpoint", queue_endpoint_);
		reader.read("allow_insecure_tls", allow_insecure_tls_);
		reader.read("service.executable", service_executable_);
		reader.read("service.working_directory", service_working_directory_);
		reader.read("service.arguments", service_arguments_);
		reader.read("service.stop_timeout_seconds", stop_timeout_seconds_);
		reader.read("service.startup_timeout_seconds", startup_timeout_seconds_);
		reader.read("service.watchdog_enabled", watchdog_enabled_);
		reader.read("health.kind", health_kind_);
		reader.read("health.host", health_host_);
		reader.read("health.path", health_path_);
		reader.read("health.port", health_port_);
		reader.read("health.expected_status", health_expected_status_);
		reader.read("health.timeout_ms", health_timeout_ms_);
		reader.read("health.interval_ms", health_interval_ms_);
		reader.read("health.success_threshold", health_success_threshold_);
		reader.read("health.failure_threshold", health_failure_threshold_);
		loaded_ = reader.result();
	}

	auto Configurations::parse(const ArgumentParser& arguments) -> void
	{
		auto int_target = arguments.to_int("--write_console_log");
		if (int_target != std::nullopt)
		{
			write_console_log_ = int_target.value();
		}

		int_target = arguments.to_int("--write_file_log");
		if (int_target != std::nullopt)
		{
			write_file_log_ = int_target.value();
		}

		auto string_target = arguments.to_string("--main_title");
		if (string_target != std::nullopt)
		{
			main_title_ = string_target.value();
		}

		string_target = arguments.to_string("--device_id");
		if (string_target != std::nullopt)
		{
			device_id_ = string_target.value();
		}

		string_target = arguments.to_string("--group");
		if (string_target != std::nullopt)
		{
			group_ = string_target.value();
		}

		string_target = arguments.to_string("--queue_url");
		if (string_target != std::nullopt)
		{
			queue_url_ = string_target.value();
		}

		string_target = arguments.to_string("--version_root");
		if (string_target != std::nullopt)
		{
			version_root_ = string_target.value();
		}

		string_target = arguments.to_string("--service_root");
		if (string_target != std::nullopt)
		{
			service_root_ = string_target.value();
		}

		string_target = arguments.to_string("--s3_bucket");
		if (string_target != std::nullopt)
		{
			s3_bucket_ = string_target.value();
		}

		string_target = arguments.to_string("--s3_region");
		if (string_target != std::nullopt)
		{
			s3_region_ = string_target.value();
		}

		string_target = arguments.to_string("--s3_endpoint");
		if (string_target != std::nullopt)
		{
			s3_endpoint_ = string_target.value();
		}

		string_target = arguments.to_string("--queue_region");
		if (string_target != std::nullopt)
		{
			queue_region_ = string_target.value();
		}

		string_target = arguments.to_string("--queue_endpoint");
		if (string_target != std::nullopt)
		{
			queue_endpoint_ = string_target.value();
		}

		auto bool_target = arguments.to_bool("--allow_insecure_tls");
		if (bool_target != std::nullopt)
		{
			allow_insecure_tls_ = bool_target.value();
		}
	}

	auto Configurations::validate_configuration(void) -> void
	{
		if (log_root_path_.empty())
		{
			log_root_path_ = root_path_;
		}
		else if (log_root_path_.back() != '/' && log_root_path_.back() != '\\')
		{
			log_root_path_ += '/';
		}

		std::replace(main_title_.begin(), main_title_.end(), '/', '_');
		std::replace(main_title_.begin(), main_title_.end(), '\\', '_');

		if (write_file_log_ < (int)LogTypes::None || write_file_log_ > (int)LogTypes::Packet)
		{
			write_file_log_ = (int)LogTypes::Information;
		}

		if (write_console_log_ < (int)LogTypes::None || write_console_log_ > (int)LogTypes::Packet)
		{
			write_console_log_ = (int)LogTypes::Information;
		}

		if (write_interval_ < 0 || write_interval_ > 65535)
		{
			write_interval_ = 1000;
		}

		if (visibility_timeout_seconds_ < 1 || visibility_timeout_seconds_ > 43200)
		{
			visibility_timeout_seconds_ = 300;
		}
		if (poll_wait_seconds_ < 0 || poll_wait_seconds_ > 20)
		{
			poll_wait_seconds_ = 20;
		}

		if (stop_timeout_seconds_ < 1)
		{
			stop_timeout_seconds_ = 30;
		}

		if (startup_timeout_seconds_ < 1)
		{
			startup_timeout_seconds_ = 60;
		}

		if (health_interval_ms_ < 1)
		{
			health_interval_ms_ = 1000;
		}

		if (health_timeout_ms_ < 1)
		{
			health_timeout_ms_ = 2000;
		}

		if (health_success_threshold_ < 1)
		{
			health_success_threshold_ = 1;
		}

		if (health_failure_threshold_ < 1)
		{
			health_failure_threshold_ = 3;
		}

		if (health_kind_ != "process" && health_kind_ != "tcp" && health_kind_ != "http")
		{
			health_kind_ = "process";
		}

		if (version_root_.empty())
		{
			version_root_ = (std::filesystem::path(root_path_) / "versions").string();
		}

		if (keep_previous_releases_ < 0)
		{
			keep_previous_releases_ = 2;
		}

		if (s3_region_.empty())
		{
			s3_region_ = "us-east-1";
		}

		if (queue_region_.empty())
		{
			queue_region_ = s3_region_;
		}

		if (queue_endpoint_.empty())
		{
			queue_endpoint_ = s3_endpoint_;
		}
	}
}
