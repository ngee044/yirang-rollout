#pragma once

#ifdef _WIN32
#include "WindowsProcessSupervisor.h"
#include "WindowsSystemControl.h"
#else
#include "PosixProcessSupervisor.h"
#include "PosixSystemControl.h"
#endif

namespace Process
{
#ifdef _WIN32
	using NativeProcessSupervisor = WindowsProcessSupervisor;
	using NativeSystemControl = WindowsSystemControl;
#else
	using NativeProcessSupervisor = PosixProcessSupervisor;
	using NativeSystemControl = PosixSystemControl;
#endif
}
