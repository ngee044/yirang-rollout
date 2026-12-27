#include "NetworkProbe.h"

#include <curl/curl.h>

#include <algorithm>
#include <format>
#include <mutex>
#include <string>

namespace Health
{
	namespace
	{
		auto ensure_global_initialised(void) -> void
		{
			static std::once_flag once;
			std::call_once(once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
		}

		auto append_body(char* data, size_t size, size_t count, void* user) -> size_t
		{
			const size_t length = size * count;
			if (user != nullptr)
			{
				static_cast<std::string*>(user)->append(data, length);
			}

			return length;
		}

		auto normalise_path(const std::string& path) -> std::string
		{
			if (path.empty())
			{
				return "/";
			}

			return (path.front() == '/') ? path : ("/" + path);
		}
	}

	NetworkProbe::NetworkProbe(const HealthCheckSpec& spec, std::chrono::steady_clock::time_point deadline) : spec_(spec), deadline_(deadline)
	{
		ensure_global_initialised();
	}

	auto NetworkProbe::validate(const HealthCheckSpec& spec) -> std::expected<void, std::string>
	{
		if (spec.kind != CheckKind::Process && (spec.port < 1 || spec.port > 65535))
		{
			return std::unexpected(std::format("health.port must be within 1-65535 for tcp/http checks, got {}", spec.port));
		}

		return {};
	}

	auto NetworkProbe::probe(void) -> std::expected<void, std::string>
	{
		auto valid = validate(spec_);
		if (!valid)
		{
			return valid;
		}

		auto timeout = spec_.timeout;
		if (deadline_ != std::chrono::steady_clock::time_point::max())
		{
			const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline_ - std::chrono::steady_clock::now());
			if (remaining <= std::chrono::milliseconds::zero())
			{
				return std::unexpected("readiness deadline expired");
			}
			timeout = std::min(timeout, remaining);
		}
		if (spec_.kind == CheckKind::Tcp)
		{
			return probe_tcp(static_cast<long>(timeout.count()));
		}

		if (spec_.kind == CheckKind::Http)
		{
			return probe_http(static_cast<long>(timeout.count()));
		}

		return std::unexpected("NetworkProbe supports tcp and http checks only");
	}

	auto NetworkProbe::probe_tcp(long timeout_ms) -> std::expected<void, std::string>
	{
		CURL* handle = curl_easy_init();
		if (handle == nullptr)
		{
			return std::unexpected("cannot initialise curl handle");
		}

		const std::string url = std::format("http://{}:{}", spec_.host, spec_.port);

		curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
		curl_easy_setopt(handle, CURLOPT_CONNECT_ONLY, 1L);
		curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS, timeout_ms);
		curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(handle, CURLOPT_PROXY, "");

		const CURLcode code = curl_easy_perform(handle);
		curl_easy_cleanup(handle);

		if (code != CURLE_OK)
		{
			return std::unexpected(std::format("cannot connect to {}:{} — {}", spec_.host, spec_.port, curl_easy_strerror(code)));
		}

		return {};
	}

	auto NetworkProbe::probe_http(long timeout_ms) -> std::expected<void, std::string>
	{
		CURL* handle = curl_easy_init();
		if (handle == nullptr)
		{
			return std::unexpected("cannot initialise curl handle");
		}

		const std::string url = std::format("http://{}:{}{}", spec_.host, spec_.port, normalise_path(spec_.path));
		const auto endpoint = url.substr(0, url.find_first_of("?#"));
		std::string body;

		curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
		curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, timeout_ms);
		curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS, timeout_ms);
		curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(handle, CURLOPT_PROXY, "");
		curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, append_body);
		curl_easy_setopt(handle, CURLOPT_WRITEDATA, spec_.expected_body.empty() ? nullptr : &body);

		const CURLcode code = curl_easy_perform(handle);
		if (code != CURLE_OK)
		{
			const std::string reason = curl_easy_strerror(code);
			curl_easy_cleanup(handle);

			return std::unexpected(std::format("cannot request {} — {}", endpoint, reason));
		}

		long response_code = 0;
		curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &response_code);
		curl_easy_cleanup(handle);

		if (response_code != static_cast<long>(spec_.expected_status))
		{
			return std::unexpected(std::format("unexpected status from {} — got {}, expected {}", endpoint, response_code, spec_.expected_status));
		}

		if (!spec_.expected_body.empty() && body.find(spec_.expected_body) == std::string::npos)
		{
			return std::unexpected(std::format("response body from {} does not contain the expected text", endpoint));
		}

		return {};
	}
}
