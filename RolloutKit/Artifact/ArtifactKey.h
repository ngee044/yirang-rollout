#pragma once

#include "ReleasePath.h"

#include <expected>
#include <string>

namespace Artifact
{
	using Storage::validate_release_id;

	auto make_object_key(const std::string& release_id, const std::string& install_path) -> std::expected<std::string, std::string>;
}
