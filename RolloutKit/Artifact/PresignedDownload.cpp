#include "PresignedDownload.h"

#include <curl/curl.h>

#include <charconv>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string_view>

namespace Artifact
{
	namespace
	{
		using Url = std::unique_ptr<CURLU, decltype(&curl_url_cleanup)>;

		auto part(CURLU* url, CURLUPart field, unsigned flags = 0) -> std::string
		{
			char* value = nullptr;
			if (curl_url_get(url, field, &value, flags) != CURLUE_OK)
			{
				return {};
			}
			std::string result(value);
			curl_free(value);
			return result;
		}

		auto trusted_origin(const StoreOptions& options, CURLU* url, const std::string& key) -> bool
		{
			const auto scheme = part(url, CURLUPART_SCHEME);
			const auto host = part(url, CURLUPART_HOST);
			const auto port = part(url, CURLUPART_PORT, CURLU_DEFAULT_PORT);
			const auto path = part(url, CURLUPART_PATH, CURLU_URLDECODE);
			if (options.bucket.empty() || host.empty() || (scheme != "http" && scheme != "https"))
			{
				return false;
			}

			if (!options.endpoint.empty())
			{
				const auto endpoint = options.endpoint.find("://") == std::string::npos ? "https://" + options.endpoint : options.endpoint;
				Url configured(curl_url(), curl_url_cleanup);
				if (!configured || curl_url_set(configured.get(), CURLUPART_URL, endpoint.c_str(), CURLU_DISALLOW_USER) != CURLUE_OK)
				{
					return false;
				}
				auto prefix = part(configured.get(), CURLUPART_PATH, CURLU_URLDECODE);
				while (prefix.ends_with('/'))
				{
					prefix.pop_back();
				}
				return scheme == part(configured.get(), CURLUPART_SCHEME) && host == part(configured.get(), CURLUPART_HOST)
					   && port == part(configured.get(), CURLUPART_PORT, CURLU_DEFAULT_PORT) && path == prefix + "/" + options.bucket + "/" + key;
			}

			if (scheme != "https" || port != "443")
			{
				return false;
			}
			const auto domain = options.region.starts_with("cn-") ? ".amazonaws.com.cn" : ".amazonaws.com";
			const auto matches = [&](const std::string& server)
			{ return (host == options.bucket + "." + server && path == "/" + key) || (host == server && path == "/" + options.bucket + "/" + key); };
			return matches("s3." + options.region + domain) || (options.region == "us-east-1" && matches("s3.amazonaws.com"));
		}

		auto number(std::string_view value) -> int
		{
			int result = -1;
			auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
			return parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size() ? result : -1;
		}

		auto validity(std::string_view query) -> std::expected<void, std::string>
		{
			using namespace std::chrono;
			std::string_view date;
			int lifetime = 0;
			bool signed_request = false;
			while (!query.empty())
			{
				const auto end = query.find('&');
				const auto field = query.substr(0, end);
				if (field.starts_with("X-Amz-Date="))
				{
					date = field.substr(sizeof("X-Amz-Date=") - 1);
				}
				else if (field.starts_with("X-Amz-Expires="))
				{
					lifetime = number(field.substr(sizeof("X-Amz-Expires=") - 1));
				}
				else if (field.starts_with("X-Amz-Signature=") && field.size() > sizeof("X-Amz-Signature=") - 1)
				{
					signed_request = true;
				}
				if (end == query.npos)
				{
					break;
				}
				query.remove_prefix(end + 1);
			}
			if (!signed_request || lifetime < 1 || lifetime > 604800 || date.size() != 16 || date[8] != 'T' || date[15] != 'Z')
			{
				return std::unexpected("invalid presigned download URL");
			}
			const year_month_day day{ year(number(date.substr(0, 4))), month(number(date.substr(4, 2))), std::chrono::day(number(date.substr(6, 2))) };
			const auto h = number(date.substr(9, 2));
			const auto m = number(date.substr(11, 2));
			const auto s = number(date.substr(13, 2));
			if (!day.ok() || h < 0 || h > 23 || m < 0 || m > 59 || s < 0 || s > 59)
			{
				return std::unexpected("invalid presigned download timestamp");
			}
			const auto expires = sys_days(day) + hours(h) + minutes(m) + seconds(s) + seconds(lifetime);
			if (system_clock::now() >= expires)
			{
				return std::unexpected("presigned URL expired; reissue download_version");
			}
			return {};
		}

		auto write_file(char* data, size_t size, size_t count, void* destination) -> size_t
		{
			auto& output = *static_cast<std::ofstream*>(destination);
			const auto bytes = size * count;
			output.write(data, static_cast<std::streamsize>(bytes));
			return output.good() ? bytes : 0;
		}
	}

	PresignedDownload::PresignedDownload(const StoreOptions& options) : options_(options) {}

	auto PresignedDownload::download(const std::string& object_key, const std::string& url, const std::string& local_path) -> std::expected<void, DownloadError>
	{
		Url parsed(curl_url(), curl_url_cleanup);
		if (!parsed || url.find('\0') != std::string::npos || url.find('#') != std::string::npos
			|| curl_url_set(parsed.get(), CURLUPART_URL, url.c_str(), CURLU_DISALLOW_USER | CURLU_PATH_AS_IS) != CURLUE_OK
			|| !trusted_origin(options_, parsed.get(), object_key))
		{
			return std::unexpected(DownloadError{ "download URL does not match the configured S3 object", true });
		}
		auto valid = validity(part(parsed.get(), CURLUPART_QUERY));
		if (!valid)
		{
			return std::unexpected(DownloadError{ valid.error(), true });
		}

		std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
		if (!curl)
		{
			return std::unexpected(DownloadError{ "cannot initialise HTTP transfer", false });
		}
		std::error_code error;
		std::filesystem::create_directories(std::filesystem::path(local_path).parent_path(), error);
		if (error)
		{
			return std::unexpected(DownloadError{ error.message(), false });
		}
		std::ofstream output(local_path, std::ios::binary | std::ios::trunc);
		if (!output.is_open())
		{
			return std::unexpected(DownloadError{ "cannot create download file", false });
		}

		curl_easy_setopt(curl.get(), CURLOPT_CURLU, parsed.get());
		curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS_STR, "http,https");
		curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);
		curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 5L);
		curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 300L);
		curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, options_.allow_insecure_tls ? 0L : 1L);
		curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, options_.allow_insecure_tls ? 0L : 2L);
		curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, write_file);
		curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &output);
		const auto transferred = curl_easy_perform(curl.get());
		output.close();

		if (transferred != CURLE_OK || !output)
		{
			return std::unexpected(
				DownloadError{ std::format("download failed for '{}': {}", object_key, output ? curl_easy_strerror(transferred) : "file write failed"), false });
		}
		long status = 0;
		curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
		if (status == 200)
		{
			return {};
		}
		if (status == 404)
		{
			return std::unexpected(DownloadError{ std::format("artifact '{}' does not exist in the store", object_key), true });
		}
		if (status == 403 || status == 400)
		{
			std::ifstream response(local_path, std::ios::binary);
			std::string body(4096, '\0');
			response.read(body.data(), static_cast<std::streamsize>(body.size()));
			if (body.contains("ExpiredToken") || body.contains("Request has expired"))
			{
				return std::unexpected(DownloadError{ "presigned URL expired; reissue download_version", true });
			}
		}
		return std::unexpected(DownloadError{ std::format("download failed for '{}': HTTP {}", object_key, status), status < 500 && status != 408 && status != 429 });
	}
}
