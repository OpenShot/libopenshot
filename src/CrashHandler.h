/**
 * @file
 * @brief Header file for CrashHandler class
 * @author Jonathan Thomas <jonathan@openshot.org>
 *
 * @ref License
 */

// Copyright (c) 2008-2019 OpenShot Studios, LLC
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef OPENSHOT_CRASH_HANDLER_H
#define OPENSHOT_CRASH_HANDLER_H

#include <cstdlib>
#include <stdio.h>
#include <signal.h>
#ifdef __MINGW32__
	#include <winsock2.h>
	#include <windows.h>
	#include <dbghelp.h>
#else
	#include <execinfo.h>
#endif
#include <errno.h>
#include <cxxabi.h>
#include "Logger.h"

namespace openshot {

	/// Reserve the editor's dedicated crash log before Python installs faulthandler.
	bool InstallCrashHandler(const std::string& path);

	/// Standalone timelines install native handlers on first use. Editor startup
	/// installs them earlier so Python can chain to them on fatal signals.
	class CrashHandler {
	private:
		CrashHandler();
		CrashHandler(CrashHandler const&) = delete;
		CrashHandler & operator=(CrashHandler const&) = delete;

	public:
		static CrashHandler *Instance();

#ifdef __MINGW32__
		static void abortHandler(int signum);
#else
		/// Method which handles crashes and logs error
		static void abortHandler(int signum, siginfo_t* si, void* unused);
#endif

		/// Method which prints a stacktrace
		static void printStackTrace(FILE *out, unsigned int max_frames);
	};

}

#endif
