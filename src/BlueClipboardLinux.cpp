// Copyright © 2026 CCP ehf.

#include "StdAfx.h"
#include "BlueClipboard.h"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "IBluePython.h"

/*
	Linux has no system clipboard API: the clipboard belongs to the display server (Wayland or X11)
	and talking to it directly would mean linking against a windowing library. Instead we use the
	standard command line clipboard tools, which every desktop distribution packages:

		Wayland: wl-copy / wl-paste   (package wl-clipboard)
		X11:     xclip or xsel

	Text is exchanged as UTF-8; the wide string overloads convert to and from UTF-32 wchar_t.

	NOTE: Running a clipboard tool takes a few milliseconds, and up to CLIPBOARD_TOOL_TIMEOUT_MS if
	the clipboard owner does not answer. So that this does not stall other tasklets, a caller in
	a tasklet that is allowed to yield waits by yielding to them until the next frame instead of
	blocking the thread (see WaitPolicy). This introduces a yield into the clipboard
	calls, which should be fine, but is different behaviour from Windows and macOS, whose
	clipboard calls never yield.
*/

namespace
{
// A clipboard owner that never answers must not hang the caller
constexpr int CLIPBOARD_TOOL_TIMEOUT_MS = 2000;

// How often a caller that can't yield checks whether a tool has exited
constexpr std::chrono::milliseconds CLIPBOARD_TOOL_POLL_INTERVAL( 1 );

// Exit status used by posix_spawn's child when the program could not be executed
constexpr int EXIT_NOT_FOUND = 127;

using Command = std::vector<const char*>;

enum class ClipboardToolResult
{
	OK, // Tool ran and succeeded
	FAILED, // Tool ran but reported an error, e.g. no text on the clipboard
	NOT_FOUND, // Tool is not installed
	INTERRUPTED, // The waiting tasklet was killed
	TIMED_OUT, // Tool did not finish before the deadline and was killed
};

/*
	Decides how a clipboard call waits between checks on a running tool, based on the caller.
	In a tasklet that is allowed to yield, it yields to other tasklets until the next frame; see
	the NOTE at the top of this file. Callers that can't yield block the thread instead, as on
	Windows and macOS.
*/
class WaitPolicy
{
public:
	WaitPolicy();
	WaitPolicy( const WaitPolicy& ) = delete;
	WaitPolicy& operator=( const WaitPolicy& ) = delete;

	// True if the caller is a tasklet that can yield, so waiting yields rather than blocking the thread
	bool CanYield() const;

	// Waits until the next check: yields the tasklet until the next frame if it can yield,
	// otherwise sleeps the thread briefly. Returns false if the tasklet was killed while waiting,
	// in which case a Python exception is set.
	bool YieldOrSleep() const;

private:
	bool m_canYield;
};

WaitPolicy::WaitPolicy() :
	m_canYield( PyOS && PyOS->CanYield() )
{
}

bool WaitPolicy::CanYield() const
{
	return m_canYield;
}

bool WaitPolicy::YieldOrSleep() const
{
	if( m_canYield )
	{
		return PyOS->Yield();
	}
	else
	{
		std::this_thread::sleep_for( CLIPBOARD_TOOL_POLL_INTERVAL );
		return true;
	}
}

std::vector<Command> GetPasteCommands()
{
	std::vector<Command> commands;
	if( std::getenv( "WAYLAND_DISPLAY" ) )
	{
		commands.push_back( { "wl-paste", "--no-newline", "--type", "text", nullptr } );
	}
	if( std::getenv( "DISPLAY" ) )
	{
		commands.push_back( { "xclip", "-selection", "clipboard", "-out", nullptr } );
		commands.push_back( { "xsel", "--clipboard", "--output", nullptr } );
	}
	return commands;
}

std::vector<Command> GetCopyCommands()
{
	std::vector<Command> commands;
	if( std::getenv( "WAYLAND_DISPLAY" ) )
	{
		commands.push_back( { "wl-copy", "--type", "text/plain;charset=utf-8", nullptr } );
	}
	if( std::getenv( "DISPLAY" ) )
	{
		commands.push_back( { "xclip", "-selection", "clipboard", "-in", nullptr } );
		commands.push_back( { "xsel", "--clipboard", "--input", nullptr } );
	}
	return commands;
}

/*
	Closes a file descriptor if it is open. Nothing can be done about a failure to close a pipe,
	so it is only logged.
*/
void CloseDescriptor( int fileDescriptor )
{
	if( fileDescriptor < 0 )
	{
		return;
	}
	if( close( fileDescriptor ) != 0 )
	{
		CCP_LOGWARN( "Failed to close clipboard tool pipe: %s", strerror( errno ) );
	}
}

/*
	Kills a tool that missed its deadline and reaps it so it does not linger as a zombie.
*/
void KillClipboardTool( pid_t pid )
{
	if( kill( pid, SIGKILL ) != 0 )
	{
		CCP_LOGWARN( "Failed to kill clipboard tool %d: %s", pid, strerror( errno ) );
	}
	int status = 0;
	if( waitpid( pid, &status, 0 ) < 0 )
	{
		CCP_LOGWARN( "Failed to reap clipboard tool %d: %s", pid, strerror( errno ) );
	}
}

/*
	Waits for the tool to exit and reaps it. Kills it at the deadline or if the tasklet is killed.
*/
ClipboardToolResult WaitForClipboardToolExit( pid_t pid, std::chrono::steady_clock::time_point deadline, const WaitPolicy& waitPolicy )
{
	int status = 0;
	while( true )
	{
		// Non-blocking: pid if ended, 0 if running, -1 on error
		const pid_t result = waitpid( pid, &status, WNOHANG );
		if( result == pid )
		{
			break;
		}
		if( result < 0 && errno != EINTR )
		{
			return ClipboardToolResult::FAILED;
		}

		// Still running
		if( std::chrono::steady_clock::now() >= deadline )
		{
			KillClipboardTool( pid );
			return ClipboardToolResult::TIMED_OUT;
		}
		if( !waitPolicy.YieldOrSleep() )
		{
			// Tasklet was killed
			KillClipboardTool( pid );
			return ClipboardToolResult::INTERRUPTED;
		}
	}

	if( !WIFEXITED( status ) )
	{
		// Crashed or killed by a signal
		return ClipboardToolResult::FAILED;
	}
	if( WEXITSTATUS( status ) == EXIT_NOT_FOUND )
	{
		// Program couldn't be run
		return ClipboardToolResult::NOT_FOUND;
	}
	// Non-zero: the tool reported an error, e.g. no text on the clipboard
	return WEXITSTATUS( status ) == 0 ? ClipboardToolResult::OK : ClipboardToolResult::FAILED;
}

/*
	Connects the tool's stdin and stdout to the given pipe ends, or to /dev/null where a pipe end
	is -1, and discards its stderr. Returns 0 on success or an error number.
*/
int AddStreamActions( int stdinSource, int stdoutTarget, posix_spawn_file_actions_t* actions )
{
	int result = 0;
	if( stdinSource >= 0 )
	{
		result = posix_spawn_file_actions_adddup2( actions, stdinSource, STDIN_FILENO );
	}
	else
	{
		result = posix_spawn_file_actions_addopen( actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0 );
	}
	if( result != 0 )
	{
		return result;
	}

	if( stdoutTarget >= 0 )
	{
		result = posix_spawn_file_actions_adddup2( actions, stdoutTarget, STDOUT_FILENO );
	}
	else
	{
		// wl-copy and xclip leave a background process serving the clipboard; it must not
		// inherit anything we wait on.
		result = posix_spawn_file_actions_addopen( actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0 );
	}
	if( result != 0 )
	{
		return result;
	}

	return posix_spawn_file_actions_addopen( actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0 );
}

/*
	Starts a tool with the given pipe ends as its stdin and stdout (-1 for /dev/null).
	Returns 0 on success or an error number.
*/
int SpawnClipboardTool( const Command& command, int stdinSource, int stdoutTarget, pid_t* pid )
{
	posix_spawn_file_actions_t actions;
	const int initResult = posix_spawn_file_actions_init( &actions );
	if( initResult != 0 )
	{
		return initResult;
	}

	int result = AddStreamActions( stdinSource, stdoutTarget, &actions );
	if( result == 0 )
	{
		char* const* argv = const_cast<char* const*>( command.data() );
		result = posix_spawnp( pid, command[0], &actions, nullptr, argv, environ );
	}

	if( posix_spawn_file_actions_destroy( &actions ) != 0 )
	{
		CCP_LOGWARN( "Failed to release the clipboard tool spawn actions" );
	}
	return result;
}

/*
	Writes all of `input` to the tool's stdin. Returns false if the write failed.
	Clipboard text is small enough that a blocking write cannot deadlock against the tool,
	which reads all of its input before doing anything else.
*/
bool WriteClipboardToolInput( int stdinPipe, const std::string& input )
{
	const char* data = input.data();
	size_t remaining = input.size();
	while( remaining > 0 )
	{
		const ssize_t written = write( stdinPipe, data, remaining );
		if( written < 0 )
		{
			if( errno == EINTR )
			{
				continue;
			}
			CCP_LOGWARN( "Failed to write to clipboard tool: %s", strerror( errno ) );
			return false;
		}
		data += written;
		remaining -= static_cast<size_t>( written );
	}
	return true;
}

/*
	Reads the tool's stdout until it closes. Returns OK once all output has been read, TIMED_OUT if
	the deadline passes first, FAILED if reading failed and INTERRUPTED if the waiting tasklet was
	killed. The caller kills the tool for anything other than OK.
*/
ClipboardToolResult ReadClipboardToolOutput( int stdoutPipe, std::chrono::steady_clock::time_point deadline, const WaitPolicy& waitPolicy, std::string* output )
{
	std::array<char, 4096> buffer;
	while( true )
	{
		const auto timeLeft = deadline - std::chrono::steady_clock::now();
		const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>( timeLeft ).count();
		if( remainingMs <= 0 )
		{
			return ClipboardToolResult::TIMED_OUT;
		}

		// A yielding caller only checks for output here and waits in YieldOrSleep below instead
		const int pollTimeoutMs = waitPolicy.CanYield() ? 0 : static_cast<int>( remainingMs );
		pollfd pollEntry = { stdoutPipe, POLLIN, 0 };
		const int ready = poll( &pollEntry, 1, pollTimeoutMs );
		if( ready < 0 )
		{
			// poll failed. EINTR only means a signal interrupted the wait, so try again
			if( errno == EINTR )
			{
				continue;
			}
			CCP_LOGWARN( "Failed to wait for clipboard tool output: %s", strerror( errno ) );
			return ClipboardToolResult::FAILED;
		}
		else if( ready == 0 )
		{
			// No output yet. A yielding caller waits for the next frame and checks again; for a
			// blocking caller, poll already waited until the deadline
			if( !waitPolicy.CanYield() )
			{
				// The deadline passed while waiting
				return ClipboardToolResult::TIMED_OUT;
			}
			if( !waitPolicy.YieldOrSleep() )
			{
				return ClipboardToolResult::INTERRUPTED;
			}
		}
		else
		{
			// The pipe is ready: there is output to read, or the tool closed its end of the pipe
			const ssize_t bytesRead = read( stdoutPipe, buffer.data(), buffer.size() );
			if( bytesRead < 0 )
			{
				// read failed. EINTR only means a signal interrupted the read, so try again
				if( errno == EINTR )
				{
					continue;
				}
				CCP_LOGWARN( "Failed to read clipboard tool output: %s", strerror( errno ) );
				return ClipboardToolResult::FAILED;
			}
			else if( bytesRead == 0 )
			{
				// End of output: the tool closed its end of the pipe, so everything has been read
				return ClipboardToolResult::OK;
			}
			else
			{
				// Got some output; keep reading until the end
				output->append( buffer.data(), static_cast<size_t>( bytesRead ) );
			}
		}
	}
}

/*
	Runs a clipboard tool, optionally writing `input` to its stdin and/or capturing its stdout.
	posix_spawn is used rather than fork so this is safe in a multi-threaded process.
*/
ClipboardToolResult RunClipboardTool( const Command& command, const std::string* input, const WaitPolicy& waitPolicy, std::string* output )
{
	int inPipe[2] = { -1, -1 };
	int outPipe[2] = { -1, -1 };
	const bool isInPipeFailed = input && pipe2( inPipe, O_CLOEXEC ) != 0;
	const bool isOutPipeFailed = !isInPipeFailed && output && pipe2( outPipe, O_CLOEXEC ) != 0;
	if( isInPipeFailed || isOutPipeFailed )
	{
		for( int fileDescriptor : { inPipe[0], inPipe[1], outPipe[0], outPipe[1] } )
		{
			CloseDescriptor( fileDescriptor );
		}
		return ClipboardToolResult::FAILED;
	}

	pid_t pid = 0;
	const int spawnResult = SpawnClipboardTool( command, inPipe[0], outPipe[1], &pid );

	// The child has its own copies of these ends now
	CloseDescriptor( inPipe[0] );
	CloseDescriptor( outPipe[1] );

	if( spawnResult != 0 )
	{
		CloseDescriptor( inPipe[1] );
		CloseDescriptor( outPipe[0] );
		return spawnResult == ENOENT ? ClipboardToolResult::NOT_FOUND : ClipboardToolResult::FAILED;
	}

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds( CLIPBOARD_TOOL_TIMEOUT_MS );

	if( input )
	{
		const bool isWriteComplete = WriteClipboardToolInput( inPipe[1], *input );
		CloseDescriptor( inPipe[1] );
		if( !isWriteComplete )
		{
			// The tool only got part of the text, so don't let it finish
			KillClipboardTool( pid );
			return ClipboardToolResult::FAILED;
		}
	}
	if( output )
	{
		const ClipboardToolResult readResult = ReadClipboardToolOutput( outPipe[0], deadline, waitPolicy, output );
		CloseDescriptor( outPipe[0] );
		if( readResult != ClipboardToolResult::OK )
		{
			// Don't wait for the tool: its output is incomplete, so whatever it exits with,
			// the result is the reason reading stopped
			KillClipboardTool( pid );
			return readResult;
		}
	}

	return WaitForClipboardToolExit( pid, deadline, waitPolicy );
}

BlueClipboard::OperationResult GetUtf8( std::string& data )
{
	const WaitPolicy waitPolicy;
	const auto commands = GetPasteCommands();
	for( const auto& command : commands )
	{
		std::string text;
		switch( RunClipboardTool( command, nullptr, waitPolicy, &text ) )
		{
		case ClipboardToolResult::OK:
			data = std::move( text );
			return BlueClipboard::CLIPBOARD_OK;
		case ClipboardToolResult::FAILED:
			// The tool works but the clipboard holds nothing representable as text, matching
			// what Windows and macOS report for an empty or non-text clipboard.
			return BlueClipboard::CLIPBOARD_INCOMPATIBLE_FORMAT;
		case ClipboardToolResult::INTERRUPTED:
		case ClipboardToolResult::TIMED_OUT:
			return BlueClipboard::CLIPBOARD_FAILURE;
		case ClipboardToolResult::NOT_FOUND:
			break;
		}
	}
	return BlueClipboard::CLIPBOARD_FAILURE;
}

BlueClipboard::OperationResult SetUtf8( const std::string& data )
{
	const WaitPolicy waitPolicy;
	const auto commands = GetCopyCommands();
	for( const auto& command : commands )
	{
		switch( RunClipboardTool( command, &data, waitPolicy, nullptr ) )
		{
		case ClipboardToolResult::OK:
			return BlueClipboard::CLIPBOARD_OK;
		case ClipboardToolResult::FAILED:
		case ClipboardToolResult::INTERRUPTED:
		case ClipboardToolResult::TIMED_OUT:
			return BlueClipboard::CLIPBOARD_FAILURE;
		case ClipboardToolResult::NOT_FOUND:
			break;
		}
	}
	return BlueClipboard::CLIPBOARD_FAILURE;
}
}

BlueClipboard::OperationResult BlueClipboard::GetData( std::string& data ) const
{
	return GetUtf8( data );
}

BlueClipboard::OperationResult BlueClipboard::GetData( std::wstring& data ) const
{
	std::string utf8;
	const auto result = GetUtf8( utf8 );
	if( result == CLIPBOARD_OK )
	{
		// Widens byte by byte, so this is correct for ASCII only.
		// TODO: Use UTF8ToWide once carbon-core's Linux implementation no longer pads its result with NULs.
		data = std::wstring( utf8.begin(), utf8.end() );
	}
	return result;
}

BlueClipboard::OperationResult BlueClipboard::SetData( const std::string& data )
{
	return SetUtf8( data );
}

BlueClipboard::OperationResult BlueClipboard::SetData( const std::wstring& data )
{
	return SetUtf8( WideToUTF8( data ) );
}
