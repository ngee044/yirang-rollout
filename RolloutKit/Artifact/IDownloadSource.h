#pragma once

#include <expected>
#include <string>

namespace Artifact
{
	struct DownloadError
	{
		std::string message;
		bool permanent;
	};

	class IDownloadSource
	{
	public:
		virtual ~IDownloadSource(void) = default;
		virtual auto download(const std::string& object_key, const std::string& url, const std::string& local_path) -> std::expected<void, DownloadError> = 0;
	};
}
