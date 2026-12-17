// Copyright © 2026 CCP ehf.

#include "BlueSysInfo.h"
#include <pdm.h>

#include <charconv>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <netdb.h>

namespace
{
const int64_t s_startTime = TimeNow();

std::string GetHomeDirectory()
{
	const char* home = std::getenv( "HOME" );
	return home ? std::string( home ) : std::string();
}

/*
	Parses a decimal integer, ignoring leading whitespace. Returns the fallback if the text does
	not start with a number.
*/
int ParseInteger( const std::string& text, int fallback )
{
	const auto start = text.find_first_not_of( " \t" );
	if( start == std::string::npos )
	{
		return fallback;
	}

	int value = 0;
	const char* begin = text.data() + start;
	const char* end = text.data() + text.size();
	const auto result = std::from_chars( begin, end, value );
	return result.ec == std::errc() ? value : fallback;
}

/*
	Looks up XDG_DOCUMENTS_DIR. It is normally not an environment variable but an entry in
	$XDG_CONFIG_HOME/user-dirs.dirs (written by xdg-user-dirs), e.g.
		XDG_DOCUMENTS_DIR="$HOME/Documents"
	An environment variable of the same name takes precedence. Returns an empty string if not set.
*/
std::string GetXdgDocumentsDirectory( const std::string& home )
{
	if( const char* fromEnvironment = std::getenv( "XDG_DOCUMENTS_DIR" ) )
	{
		return fromEnvironment;
	}

	std::string configHome;
	const char* xdgConfigHome = std::getenv( "XDG_CONFIG_HOME" );
	if( xdgConfigHome && xdgConfigHome[0] != '\0' )
	{
		configHome = xdgConfigHome;
	}
	else if( !home.empty() )
	{
		configHome = home + "/.config";
	}
	else
	{
		return {};
	}

	std::ifstream userDirs( configHome + "/user-dirs.dirs" );
	std::string line;
	const std::string key = "XDG_DOCUMENTS_DIR=";
	while( std::getline( userDirs, line ) )
	{
		if( line.compare( 0, key.size(), key ) != 0 )
		{
			continue;
		}

		std::string value = line.substr( key.size() );
		if( value.size() >= 2 && value.front() == '"' && value.back() == '"' )
		{
			value = value.substr( 1, value.size() - 2 );
		}

		const std::string homeToken = "$HOME";
		if( value.compare( 0, homeToken.size(), homeToken ) == 0 )
		{
			value = home + value.substr( homeToken.size() );
		}
		return value;
	}
	return {};
}

/*
	Returns the fully qualified host name if one can be determined, otherwise the plain host name.
*/
std::string GetFullyQualifiedHostName()
{
	std::string host = PDM::GetMachineName();
	if( host.empty() || host.find( '.' ) != std::string::npos )
	{
		return host;
	}

	addrinfo hints = {};
	hints.ai_family = AF_UNSPEC;
	hints.ai_flags = AI_CANONNAME;
	addrinfo* info = nullptr;
	if( getaddrinfo( host.c_str(), nullptr, &hints, &info ) == 0 && info )
	{
		if( info->ai_canonname )
		{
			host = info->ai_canonname;
		}
		freeaddrinfo( info );
	}
	return host;
}

/*
	Reads an integer field such as "cpu family" from /proc/cpuinfo. Not every architecture
	reports every field (ARM has no "cpu family"), so missing fields return the fallback.
*/
int ReadCpuInfoField( const std::string& field, int fallback )
{
	std::ifstream cpuInfo( "/proc/cpuinfo" );
	std::string line;
	while( std::getline( cpuInfo, line ) )
	{
		const auto colon = line.find( ':' );
		if( colon == std::string::npos )
		{
			continue;
		}
		std::string key = line.substr( 0, colon );
		key.erase( key.find_last_not_of( " \t" ) + 1 );
		if( key == field )
		{
			return ParseInteger( line.substr( colon + 1 ), fallback );
		}
	}
	return fallback;
}
}

std::wstring BlueSysInfo::GetUserDocumentsDirectory() const
{
	const std::string home = GetHomeDirectory();

	std::string path = GetXdgDocumentsDirectory( home );
	if( path.empty() && !home.empty() )
	{
		path = home + "/Documents";
	}

	std::error_code error;
	if( !path.empty() && std::filesystem::is_directory( path, error ) )
	{
		return UTF8ToWide( path );
	}

	// Desktop-less systems (servers, containers, CI) often have no Documents folder. Callers expect an
	// existing, writable directory, so fall back to the home directory as xdg-user-dirs itself does.
	return UTF8ToWide( home );
}

std::wstring BlueSysInfo::GetSharedApplicationDataDirectory() const
{
	const char* xdgDataHome = std::getenv( "XDG_DATA_HOME" );

	std::string sharedApplicationDataPath;

	if( xdgDataHome && xdgDataHome[0] != '\0' )
	{
		sharedApplicationDataPath = xdgDataHome;
	}
	else
	{
		// Fallback to ~/.local/share if XDG not found
		const std::string home = GetHomeDirectory();
		if( home.empty() )
		{
			return L"";
		}
		sharedApplicationDataPath = home + "/.local/share";
	}
	return UTF8ToWide( sharedApplicationDataPath );
}

std::wstring BlueSysInfo::GetUserApplicationDataDirectory() const
{
	return GetSharedApplicationDataDirectory();
}

std::wstring BlueSysInfo::GetSharedFontsDirectory() const
{
	return L"/usr/share/fonts";
}

std::wstring BlueSysInfo::GetSystemFontsDirectory() const
{
	return GetSharedFontsDirectory();
}

uint32_t BlueSysInfo::GetProcessBitCount() const
{
	return CcpGetProcessBitCount();
}

uint32_t BlueSysInfo::GetSystemBitCount() const
{
	return 64;
}

uint64_t BlueSysInfo::GetProcessStartTime() const
{
	return s_startTime;
}

std::string BlueSysInfo::GetMachineUuid() const
{
	return PDM::GetMachineUuidString();
}

std::wstring BlueSysInfo::GetMachineName() const
{
	// Short host name, matching GetComputerNameW on Windows and the macOS implementation.
	std::string host = PDM::GetMachineName();
	host = host.substr( 0, host.find( '.' ) );
	return UTF8ToWide( host );
}

std::wstring BlueSysInfo::GetDomainName() const
{
	// First label of the DNS domain (e.g. "corp" for "machine.corp.example.com"), matching
	// DnsHostnameToComputerNameW on Windows and the macOS implementation. Empty if the host
	// has no DNS domain.
	const std::string host = GetFullyQualifiedHostName();
	const auto firstDot = host.find( '.' );
	if( firstDot == std::string::npos )
	{
		return {};
	}
	const std::string domain = host.substr( firstDot + 1 );
	return UTF8ToWide( domain.substr( 0, domain.find( '.' ) ) );
}

BlueSysInfoCpu::BlueSysInfoCpu() :
	m_extensions( PDM::GetCPUInfo().extensions )
{
	auto pdmCpu = PDM::GetCPUInfo();
	m_mHz = pdmCpu.frequency;
	m_brand = pdmCpu.brand;
	m_logicalCpuCount = pdmCpu.logicalCoreCount;
	m_bitCount = static_cast<uint32_t>( pdmCpu.bitness );
	// PDM does not report the CPU family, so read it from the kernel (x86 only; 0 elsewhere).
	m_family = static_cast<uint32_t>( ReadCpuInfoField( "cpu family", 0 ) );

	std::string vendor = pdmCpu.vendor;
	int model = pdmCpu.model;
	int stepping = pdmCpu.stepping;
	m_revision = static_cast<uint32_t>( ( model << 8 ) | stepping ); // Same encoding as macOS

	switch( pdmCpu.architecture )
	{
	case PDM::CPUArchitecture::UNKNOWN: {
		m_architecture = "UNKNOWN";
		break;
	}

	case PDM::CPUArchitecture::X86: {
		m_architecture = "x86";
		break;
	}

	case PDM::CPUArchitecture::X86_64: {
		m_architecture = "AMD64";
		break;
	}

	case PDM::CPUArchitecture::ARM: {
		m_architecture = "ARM";
		break;
	}

	case PDM::CPUArchitecture::ARM64: {
		m_architecture = "ARM64";
		break;
	}

	default:
		m_architecture = "UNKNOWN";
	}

	std::string platform = m_architecture;
	if( pdmCpu.architecture == PDM::CPUArchitecture::X86_64 && vendor.find( "Intel" ) != std::string::npos )
	{
		platform = "Intel64";
	}

	std::stringstream identifierStream;

	identifierStream
		<< platform
		<< " Family " << m_family
		<< " Model " << model
		<< " Stepping " << stepping
		<< ", " << vendor;

	m_identifier = identifierStream.str();
}


BlueSysInfoOs::BlueSysInfoOs()
{
	m_platform = LINUX;
	m_suite = DESKTOP;

	m_majorVersion = ParseInteger( PDM::GetOSMajorVersion(), 0 );
	m_minorVersion = ParseInteger( PDM::GetOSMinorVersion(), 0 );
	m_buildNumber = ParseInteger( PDM::GetOSBuildNumber(), 0 );
}

BlueSysInfoMemory::BlueSysInfoMemory()
{
	CcpProcessMemoryInfo info;
	if( CcpGetProcessMemoryInfo( info ) )
	{
		m_workingSet = static_cast<uint64_t>( info.workingSetSize );
		m_pageFile = static_cast<uint64_t>( info.pageFileUsage );
		m_pageFaultCount = static_cast<uint64_t>( info.pageFaultCount );
	}

	m_totalPhysical = 0;
	m_availablePhysical = 0;

	std::ifstream memInfoFile( "/proc/meminfo" );

	if( !memInfoFile.is_open() )
	{
		return;
	}

	std::string lineEntry;
	while( std::getline( memInfoFile, lineEntry ) )
	{
		std::istringstream lineStream( lineEntry );

		std::string entryId;
		lineStream >> entryId;

		if( entryId == "MemTotal:" )
		{
			uint64_t totalPhysicalKb = 0;
			if( lineStream >> totalPhysicalKb )
			{
				m_totalPhysical = totalPhysicalKb * 1024;
			}
		}
		else if( entryId == "MemAvailable:" )
		{
			uint64_t availablePhysicalKb = 0;
			if( lineStream >> availablePhysicalKb )
			{
				m_availablePhysical = availablePhysicalKb * 1024;
			}
		}
	}
}
