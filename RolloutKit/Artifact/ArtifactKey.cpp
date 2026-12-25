#include "ArtifactKey.h"

#include <format>

namespace Artifact
{
	auto make_object_key(const std::string& release_id, const std::string& install_path) -> std::expected<std::string, std::string>
	{
		auto valid = validate_release_id(release_id);
		if (!valid)
		{
			return std::unexpected(valid.error());
		}

		auto relative = Storage::validate_relative_path(install_path, "install_path");
		if (!relative)
		{
			return std::unexpected(relative.error());
		}

		return std::format("releases/{}/{}", release_id, install_path);
	}
}
