#pragma once

#include "ArtifactTypes.h"
#include "IDownloadSource.h"

#include <expected>
#include <string>

namespace Artifact
{
	class PresignedDownload final : public IDownloadSource
	{
	public:
		explicit PresignedDownload(const StoreOptions& options);
		auto download(const std::string& object_key, const std::string& url, const std::string& local_path) -> std::expected<void, DownloadError> override;

	private:
		StoreOptions options_;
	};
}
