/**
 * @file
 * @brief Source file for CrashHandler class
 * @author Jonathan Thomas <jonathan@openshot.org>
 *
 * @ref License
 */

// Copyright (c) 2008-2019 OpenShot Studios, LLC
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "CrashHandler.h"

#include <cstring>
#include <iostream>
#include <iomanip>
#include <sstream>

using namespace std;
using namespace openshot;


#ifdef __MINGW32__
static HANDLE faultFile = INVALID_HANDLE_VALUE;
static LPTOP_LEVEL_EXCEPTION_FILTER previousFilter = nullptr;
static LONG handling = 0;
static LONG WINAPI recordException(EXCEPTION_POINTERS* exception);
#else
#include <fcntl.h>
#include <unistd.h>
#include <atomic>
#ifdef __linux__
#include <sys/syscall.h>
#endif
static int faultFile = -1;
static std::atomic_flag handling = ATOMIC_FLAG_INIT;

static void registerFatalSignals()
{
    struct sigaction action{};
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    action.sa_sigaction = CrashHandler::abortHandler;
    sigemptyset(&action.sa_mask);
    // Leave SIGPIPE alone: Python needs a broken pipe to report EPIPE.
    for (int sig : {SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGFPE})
        sigaction(sig, &action, nullptr);
}
#endif

// Open once, outside the fault path. Keep this descriptor for the process
// lifetime, independent of the rotating logger and its mutex.
bool openshot::InstallCrashHandler(const std::string& path)
{
#ifdef __MINGW32__
    if (faultFile != INVALID_HANDLE_VALUE) return true;
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, nullptr, 0);
    if (!count) return false;
    std::wstring wide(count, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, wide.data(), count);
    faultFile = CreateFileW(wide.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (faultFile == INVALID_HANDLE_VALUE) return false;
#else
    if (faultFile >= 0) return true;
    faultFile = open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
    if (faultFile < 0) return false;
    void* warmup[1];
    backtrace(warmup, 1);  // Load the unwinder before a fault.
#endif
    CrashHandler::Instance();
#ifdef __MINGW32__
    // CPython's vectored handler runs before this last-chance filter.
    signal(SIGABRT, CrashHandler::abortHandler);
    previousFilter = SetUnhandledExceptionFilter(recordException);
#else
    registerFatalSignals();
#endif
    return true;
}

#ifdef __MINGW32__
static void writeFault(const char* text)
{
    DWORD written;
    WriteFile(faultFile, text, static_cast<DWORD>(strlen(text)), &written, nullptr);
}

// Module-relative PCs remain useful with stripped builds and ASLR. Write the
// faulting PC before attempting DbgHelp, which may fail inside a dying process.
static void writePC(DWORD64 pc)
{
    MEMORY_BASIC_INFORMATION region{};
    char module[MAX_PATH] = {};
    char line[MAX_PATH + 64];
    auto address = reinterpret_cast<void*>(static_cast<uintptr_t>(pc));
    if (VirtualQuery(address, &region, sizeof(region)) && region.Type == MEM_IMAGE &&
        GetModuleFileNameA(static_cast<HMODULE>(region.AllocationBase), module, MAX_PATH)) {
        module[MAX_PATH - 1] = 0;
        const char* slash = strrchr(module, '\\');
        snprintf(line, sizeof(line), "%s+0x%llx\n", slash ? slash + 1 : module,
                 pc - reinterpret_cast<uintptr_t>(region.AllocationBase));
    } else {
        snprintf(line, sizeof(line), "unknown PC=0x%llx\n", pc);
    }
    writeFault(line);
}

static void walkFault(CONTEXT context)
{
    STACKFRAME64 frame{};
#ifdef _WIN64
    const DWORD machine = IMAGE_FILE_MACHINE_AMD64;
    frame.AddrPC.Offset = context.Rip;
    frame.AddrStack.Offset = context.Rsp;
    frame.AddrFrame.Offset = context.Rsp;
#else
    const DWORD machine = IMAGE_FILE_MACHINE_I386;
    frame.AddrPC.Offset = context.Eip;
    frame.AddrStack.Offset = context.Esp;
    frame.AddrFrame.Offset = context.Ebp;
#endif
    frame.AddrPC.Mode = frame.AddrStack.Mode = frame.AddrFrame.Mode = AddrModeFlat;
    writePC(frame.AddrPC.Offset);
    HANDLE process = GetCurrentProcess();
    if (!SymInitialize(process, nullptr, TRUE)) return;
    for (int i = 1; i < 63; ++i) {
        const DWORD64 last = frame.AddrPC.Offset;
        if (!StackWalk64(machine, process, GetCurrentThread(), &frame, &context, nullptr,
                         SymFunctionTableAccess64, SymGetModuleBase64, nullptr) || !frame.AddrPC.Offset)
            break;
        if (last != frame.AddrPC.Offset) writePC(frame.AddrPC.Offset);
    }
    SymCleanup(process);
}
#else
// No formatting streams, heap-owned strings, or Logger locks in the handler.
static void writeNumber(const char* key, unsigned long value)
{
    char digits[32];
    char* end = digits + sizeof(digits);
    char* p = end;
    *--p = '\n';
    do { *--p = '0' + value % 10; } while ((value /= 10) != 0);
    if (write(faultFile, key, strlen(key)) < 0) return;
    const auto written = write(faultFile, p, end - p);
    (void)written;
}
#endif

CrashHandler::CrashHandler()
{
#ifdef __MINGW32__
    if (faultFile == INVALID_HANDLE_VALUE)
        signal(SIGSEGV, CrashHandler::abortHandler);
#else
    if (faultFile < 0) registerFatalSignals();
#endif
}

CrashHandler *CrashHandler::Instance()
{
    // Later timelines must never replace the editor's Python handler.
    static CrashHandler instance;
    return &instance;
}

#ifdef __MINGW32__
// GpuDebug: with OPENSHOT_GPU_DEBUG set, save a small crash dump (thread
// stacks only) to %USERPROFILE%\.openshot_qt for debugging test builds.
static void writeMiniDump(EXCEPTION_POINTERS* exception = nullptr)
{
	const char* profile = getenv("USERPROFILE");
	if (!getenv("OPENSHOT_GPU_DEBUG") || !profile)
		return;
	char path[MAX_PATH];
	snprintf(path, sizeof(path), "%s\\.openshot_qt\\openshot-crash-%lu.dmp", profile, GetCurrentProcessId());
	HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (file == INVALID_HANDLE_VALUE)
		return;
	MINIDUMP_EXCEPTION_INFORMATION details{GetCurrentThreadId(), exception, FALSE};
	if (MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, MiniDumpNormal,
	                      exception ? &details : nullptr, nullptr, nullptr))
		fprintf(stderr, "Crash dump saved: %s\n", path);
	CloseHandle(file);
}

static LONG WINAPI recordException(EXCEPTION_POINTERS* exception)
{
    if (InterlockedExchange(&handling, 1)) return EXCEPTION_CONTINUE_SEARCH;
    const auto* record = exception->ExceptionRecord;
    char line[160];
    snprintf(line, sizeof(line), "Exception=0x%08lx\nThread=%lu\nInstruction=%p\n",
             record->ExceptionCode, GetCurrentThreadId(), record->ExceptionAddress);
    writeFault(line);
    if ((record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
         record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) && record->NumberParameters >= 2) {
        snprintf(line, sizeof(line), "Access=%llu\nFaultAddress=%p\n",
                 static_cast<unsigned long long>(record->ExceptionInformation[0]),
                 reinterpret_cast<void*>(record->ExceptionInformation[1]));
        writeFault(line);
    }
    walkFault(*exception->ContextRecord);
    writeMiniDump(exception);
    return previousFilter ? previousFilter(exception) : EXCEPTION_CONTINUE_SEARCH;
}

// Windows exception handler
void CrashHandler::abortHandler(int signum)
{
	if (faultFile != INVALID_HANDLE_VALUE) {
		if (InterlockedExchange(&handling, 1)) _exit(signum);
		char line[80];
		snprintf(line, sizeof(line), "Signal=%d\nThread=%lu\n", signum, GetCurrentThreadId());
		writeFault(line);
		CONTEXT context{};
		RtlCaptureContext(&context);
		walkFault(context);
		writeMiniDump();
		_exit(signum);
	}
	// Associate each signal with a signal name string.
	const char* name = NULL;
	switch( signum )
	{
		case SIGABRT: name = "SIGABRT";  break;
		case SIGSEGV: name = "SIGSEGV";  break;
		case SIGILL:  name = "SIGILL";   break;
		case SIGFPE:  name = "SIGFPE";   break;
	}

	// Notify the user which signal was caught
	if ( name )
		fprintf( stderr, "Caught signal %d (%s)\n", signum, name );
	else
		fprintf( stderr, "Caught signal %d\n", signum );

	// Dump a stack trace.
	printStackTrace(stderr, 63);
	writeMiniDump();

	// Quit
	exit( signum );
}
#else
// Linux and Mac Exception Handler
void CrashHandler::abortHandler( int signum, siginfo_t* si, void* unused )
{
	if (faultFile >= 0) {
		if (handling.test_and_set()) _exit(signum);
		writeNumber("Signal=", signum);
#ifdef __linux__
		writeNumber("Thread=", syscall(SYS_gettid));
#endif
		// A signal re-raised by Python does not carry the original fault address.
		if (si && si->si_code > 0 && (signum == SIGSEGV || signum == SIGBUS))
			writeNumber("FaultAddress=", reinterpret_cast<uintptr_t>(si->si_addr));
		void* frames[64];
		const int count = backtrace(frames, 64);
		if (count > 1) backtrace_symbols_fd(frames + 1, count - 1, faultFile);
		_exit(signum);
	}
	// Associate each signal with a signal name string.
	const char* name = NULL;
	switch( signum )
	{
		case SIGABRT: name = "SIGABRT";  break;
		case SIGSEGV: name = "SIGSEGV";  break;
		case SIGBUS:  name = "SIGBUS";   break;
		case SIGILL:  name = "SIGILL";   break;
		case SIGFPE:  name = "SIGFPE";   break;
		case SIGPIPE:  name = "SIGPIPE";   break;
	}

	// Notify the user which signal was caught
	if ( name )
		fprintf( stderr, "Caught signal %d (%s)\n", signum, name );
	else
		fprintf( stderr, "Caught signal %d\n", signum );

	// Dump a stack trace.
	printStackTrace(stderr, 63);

	// Quit
	exit( signum );
}
#endif

void CrashHandler::printStackTrace(FILE *out, unsigned int max_frames)
{
	fprintf(out, "---- Unhandled Exception: Stack Trace ----\n");
	Logger::Instance()->LogToFile("---- Unhandled Exception: Stack Trace ----\n");
	stringstream stack_output;

#ifdef __MINGW32__
	// Windows stack unwinding
	HANDLE process = GetCurrentProcess();
	HANDLE thread = GetCurrentThread();

	CONTEXT context;
	memset(&context, 0, sizeof(CONTEXT));
	context.ContextFlags = CONTEXT_FULL;
	RtlCaptureContext(&context);

	SymInitialize(process, NULL, TRUE);

	DWORD image;
	STACKFRAME64 stackframe;
	ZeroMemory(&stackframe, sizeof(STACKFRAME64));

#ifdef _M_IX86
	image = IMAGE_FILE_MACHINE_I386;
	stackframe.AddrPC.Offset = context.Eip;
	stackframe.AddrPC.Mode = AddrModeFlat;
	stackframe.AddrFrame.Offset = context.Ebp;
	stackframe.AddrFrame.Mode = AddrModeFlat;
	stackframe.AddrStack.Offset = context.Esp;
	stackframe.AddrStack.Mode = AddrModeFlat;
#elif _M_X64
    image = IMAGE_FILE_MACHINE_AMD64;
	stackframe.AddrPC.Offset = context.Rip;
	stackframe.AddrPC.Mode = AddrModeFlat;
	stackframe.AddrFrame.Offset = context.Rsp;
	stackframe.AddrFrame.Mode = AddrModeFlat;
	stackframe.AddrStack.Offset = context.Rsp;
	stackframe.AddrStack.Mode = AddrModeFlat;
#elif _M_IA64
	image = IMAGE_FILE_MACHINE_IA64;
	stackframe.AddrPC.Offset = context.StIIP;
	stackframe.AddrPC.Mode = AddrModeFlat;
	stackframe.AddrFrame.Offset = context.IntSp;
	stackframe.AddrFrame.Mode = AddrModeFlat;
	stackframe.AddrBStore.Offset = context.RsBSP;
	stackframe.AddrBStore.Mode = AddrModeFlat;
	stackframe.AddrStack.Offset = context.IntSp;
	stackframe.AddrStack.Mode = AddrModeFlat;
#endif

	// Loop through the entire stack
	for (size_t i = 0; i < max_frames; i++) {

		BOOL result = StackWalk64(
				image, process, thread,
				&stackframe, &context, NULL,
				SymFunctionTableAccess64, SymGetModuleBase64, NULL);

		if (i <= 2) { continue; } // Skip the first 3 elements (those relate to these functions)
		if (!result) { break; }

		char buffer[sizeof(SYMBOL_INFO) + MAX_SYM_NAME * sizeof(TCHAR)];
		PSYMBOL_INFO symbol = (PSYMBOL_INFO)buffer;
		symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
		symbol->MaxNameLen = MAX_SYM_NAME;
		WINBOOL found_symbol = SymFromAddr(process, stackframe.AddrPC.Offset, NULL, symbol);

		if (found_symbol) {
			printf("[%zu] %s, address 0x%llX\n", i, symbol->Name, symbol->Address);
			stack_output << left << setw(30) << symbol->Name << " " << setw(40) << std::hex << symbol->Address << std::dec << endl;
		} else {
			printf("[%zu] ???\n", i);
			stack_output << left << setw(30) << "???" << endl;
		}
	}
	SymCleanup(process);

#else
    // Linux and Mac stack unwinding
	// Storage array for stack trace address data
	void* addrlist[max_frames+1];

	// Retrieve current stack addresses
	unsigned int addrlen = backtrace( addrlist, sizeof( addrlist ) / sizeof( void* ));

	if ( addrlen == 0 )
	{
		fprintf(out, "  No stack trace found (addrlen == 0)\n");
		Logger::Instance()->LogToFile("  No stack trace found (addrlen == 0)\n");
		return;
	}

	// Resolve addresses into strings containing "filename(function+address)",
	// Actually it will be ## program address function + offset
	// this array must be free()-ed
	char** symbollist = backtrace_symbols( addrlist, addrlen );

	size_t funcnamesize = 1024;
	char funcname[1024];

	// Iterate over the returned symbol lines. Skip the first 4, it is the
	// address of this function.
	for ( unsigned int i = 4; i < addrlen; i++ )
	{
		char* begin_name   = NULL;
		char* begin_offset = NULL;
		char* end_offset   = NULL;

		// Find parentheses and +address offset surrounding the mangled name
#ifdef DARWIN
		// OSX style stack trace
      for ( char *p = symbollist[i]; *p; ++p )
      {
         if (( *p == '_' ) && ( *(p-1) == ' ' ))
            begin_name = p-1;
         else if ( *p == '+' )
            begin_offset = p-1;
      }

      if ( begin_name && begin_offset && ( begin_name < begin_offset ))
      {
         *begin_name++ = '\0';
         *begin_offset++ = '\0';

         // Mangled name is now in [begin_name, begin_offset) and caller
         // offset in [begin_offset, end_offset). now apply
         // __cxa_demangle():
         int status;
         char* ret = abi::__cxa_demangle( begin_name, &funcname[0], &funcnamesize, &status );
         if ( status == 0 )
         {
            funcname = ret; // Use possibly realloc()-ed string
            fprintf( out, "  %-30s %-40s %s\n", symbollist[i], funcname, begin_offset );
            stack_output << left << " " << setw(30) << symbollist[i] << " " << setw(40) << funcname << " " << begin_offset << endl;
         } else {
            // Demangling failed. Output function name as a C function with
            // no arguments.
            fprintf( out, "  %-30s %-38s() %s\n", symbollist[i], begin_name, begin_offset );
            stack_output << left << "  " << setw(30) << symbollist[i] << " " << setw(38) << begin_name << " " << begin_offset << endl;
         }

#else // !DARWIN - but is posix
		// not OSX style
		// ./module(function+0x15c) [0x8048a6d]
		for ( char *p = symbollist[i]; *p; ++p )
		{
			if ( *p == '(' )
				begin_name = p;
			else if ( *p == '+' )
				begin_offset = p;
			else if ( *p == ')' && ( begin_offset || begin_name ))
				end_offset = p;
		}

		if ( begin_name && end_offset && ( begin_name < end_offset ))
		{
			*begin_name++   = '\0';
			*end_offset++   = '\0';
			if ( begin_offset )
				*begin_offset++ = '\0';

			// Mangled name is now in [begin_name, begin_offset) and caller
			// offset in [begin_offset, end_offset). now apply
			// __cxa_demangle():
			int status = 0;
			char* ret = abi::__cxa_demangle( begin_name, funcname, &funcnamesize, &status );
			char* fname = begin_name;
			if ( status == 0 )
				fname = ret;

			if ( begin_offset )
			{
				fprintf( out, "  %-30s ( %-40s  + %-6s) %s\n", symbollist[i], fname, begin_offset, end_offset );
				stack_output << left << "  " << setw(30) << symbollist[i] << " " << setw(40) << fname << " " << begin_offset << " " << end_offset << endl;

			} else {
				fprintf( out, "  %-30s ( %-40s    %-6s) %s\n", symbollist[i], fname, "", end_offset );
				stack_output << left << "  " << setw(30) << symbollist[i] << " " << setw(40) << fname << " " << end_offset << endl;

			}
#endif  // !DARWIN - but is posix
		} else {
			// Couldn't parse the line? print the whole line.
			fprintf(out, "  %-40s\n", symbollist[i]);
			stack_output << left << "  " << setw(40) << symbollist[i] << endl;
		}
	}

	// Free array
	free(symbollist);
#endif

	// Write stacktrace to file (if log path set)
	Logger::Instance()->LogToFile(stack_output.str());

	fprintf(out, "---- End of Stack Trace ----\n");
	Logger::Instance()->LogToFile("---- End of Stack Trace ----\n");
}
