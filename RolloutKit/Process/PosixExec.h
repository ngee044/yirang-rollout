#pragma once

#include <cerrno>
#include <unistd.h>

namespace Process
{
	[[noreturn]] inline auto report_exec_failure(int descriptor) noexcept -> void
	{
		const int reason = errno;
		while (::write(descriptor, &reason, sizeof(reason)) < 0 && errno == EINTR)
		{
		}
		::_exit(127);
	}
}
