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

/*
	Linux has no system clipboard API: the clipboard belongs to the display server (Wayland or X11)
	and talking to it directly would mean linking against a windowing library. Instead we use the
	standard command line clipboard tools, which every desktop distribution packages:

		Wayland: wl-copy / wl-paste   (package wl-clipboard)
		X11:     xclip or xsel

	Text is exchanged as UTF-8; the wide string overloads convert to and from UTF-32 wchar_t.
*/

namespace
{
// A clipboard owner that never answers must not hang the caller
constexpr int TOOL_TIMEOUT_MS = 2000;

// How often to check whether a tool has exited
constexpr std::chrono::milliseconds TOOL_POLL_INTERVAL( 1 );

// Exit status used by posix_spawn's child when the program could not be executed
constexpr int EXIT_NOT_FOUND = 127;

using Command = std::vector<const char*>;

enum class ToolResult
{
	OK, // Tool ran and succeeded
	FAILED, // Tool ran but reported an error, e.g. no text on the clipboard
	NOT_FOUND, // Tool is not installed
};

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
void KillTool( pid_t pid )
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

ToolResult WaitForTool( pid_t pid, std::chrono::steady_clock::time_point deadline )
{
	int status = 0;
	while( true )
	{
		const pid_t result = waitpid( pid, &status, WNOHANG );
		if( result == pid )
		{
			break;
		}
		if( result < 0 && errno != EINTR )
		{
			return ToolResult::FAILED;
		}
		if( std::chrono::steady_clock::now() >= deadline )
		{
			KillTool( pid );
			return ToolResult::FAILED;
		}
		std::this_thread::sleep_for( TOOL_POLL_INTERVAL );
	}

	if( !WIFEXITED( status ) )
	{
		return ToolResult::FAILED;
	}
	if( WEXITSTATUS( status ) == EXIT_NOT_FOUND )
	{
		return ToolResult::NOT_FOUND;
	}
	return WEXITSTATUS( status ) == 0 ? ToolResult::OK : ToolResult::FAILED;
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
int SpawnTool( const Command& command, int stdinSource, int stdoutTarget, pid_t* pid )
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
bool WriteToolInput( int stdinPipe, const std::string& input )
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
	Reads the tool's stdout until it closes or the deadline passes. Returns false if reading failed.
	Running out of time is not reported here; WaitForTool kills the tool and reports it.
*/
bool ReadToolOutput( int stdoutPipe, std::chrono::steady_clock::time_point deadline, std::string* output )
{
	std::array<char, 4096> buffer;
	while( true )
	{
		const auto timeLeft = deadline - std::chrono::steady_clock::now();
		const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>( timeLeft ).count();
		if( remainingMs <= 0 )
		{
			return true;
		}

		pollfd pollEntry = { stdoutPipe, POLLIN, 0 };
		const int ready = poll( &pollEntry, 1, static_cast<int>( remainingMs ) );
		if( ready < 0 )
		{
			if( errno == EINTR )
			{
				continue;
			}
			CCP_LOGWARN( "Failed to wait for clipboard tool output: %s", strerror( errno ) );
			return false;
		}
		if( ready == 0 )
		{
			return true;
		}

		const ssize_t bytesRead = read( stdoutPipe, buffer.data(), buffer.size() );
		if( bytesRead < 0 )
		{
			if( errno == EINTR )
			{
				continue;
			}
			CCP_LOGWARN( "Failed to read clipboard tool output: %s", strerror( errno ) );
			return false;
		}
		if( bytesRead == 0 )
		{
			return true;
		}
		output->append( buffer.data(), static_cast<size_t>( bytesRead ) );
	}
}

/*
	Runs a clipboard tool, optionally writing `input` to its stdin and/or capturing its stdout.
	posix_spawn is used rather than fork so this is safe in a multi-threaded process.
*/
ToolResult RunTool( const Command& command, const std::string* input, std::string* output )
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
		return ToolResult::FAILED;
	}

	pid_t pid = 0;
	const int spawnResult = SpawnTool( command, inPipe[0], outPipe[1], &pid );

	// The child has its own copies of these ends now
	CloseDescriptor( inPipe[0] );
	CloseDescriptor( outPipe[1] );

	if( spawnResult != 0 )
	{
		CloseDescriptor( inPipe[1] );
		CloseDescriptor( outPipe[0] );
		return spawnResult == ENOENT ? ToolResult::NOT_FOUND : ToolResult::FAILED;
	}

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds( TOOL_TIMEOUT_MS );

	bool isStreamOk = true;
	if( input )
	{
		isStreamOk = WriteToolInput( inPipe[1], *input );
		CloseDescriptor( inPipe[1] );
	}
	if( output )
	{
		isStreamOk = ReadToolOutput( outPipe[0], deadline, output ) && isStreamOk;
		CloseDescriptor( outPipe[0] );
	}

	const ToolResult result = WaitForTool( pid, deadline );
	if( result == ToolResult::OK && !isStreamOk )
	{
		return ToolResult::FAILED;
	}
	return result;
}

BlueClipboard::OperationResult GetUtf8( std::string& data )
{
	const auto commands = GetPasteCommands();
	for( const auto& command : commands )
	{
		std::string text;
		switch( RunTool( command, nullptr, &text ) )
		{
		case ToolResult::OK:
			data = std::move( text );
			return BlueClipboard::CLIPBOARD_OK;
		case ToolResult::FAILED:
			// The tool works but the clipboard holds nothing representable as text, matching
			// what Windows and macOS report for an empty or non-text clipboard.
			return BlueClipboard::CLIPBOARD_INCOMPATIBLE_FORMAT;
		case ToolResult::NOT_FOUND:
			break;
		}
	}
	return BlueClipboard::CLIPBOARD_FAILURE;
}

BlueClipboard::OperationResult SetUtf8( const std::string& data )
{
	const auto commands = GetCopyCommands();
	for( const auto& command : commands )
	{
		switch( RunTool( command, &data, nullptr ) )
		{
		case ToolResult::OK:
			return BlueClipboard::CLIPBOARD_OK;
		case ToolResult::FAILED:
			return BlueClipboard::CLIPBOARD_FAILURE;
		case ToolResult::NOT_FOUND:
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
