#pragma once

#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <string>
#include <vector>
#include <algorithm>
#include <cstring>

class dump_directory_locks
{
	std::vector<HANDLE> handles;
	bool accept(HANDLE handle)
	{
		if (handle == INVALID_HANDLE_VALUE)
			return false;
		BY_HANDLE_FILE_INFORMATION info = {};
		DWORD error = ERROR_SUCCESS;
		if (!GetFileInformationByHandle(handle, &info))
			error = GetLastError();
		else if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
			error = ERROR_REPARSE_POINT_ENCOUNTERED;
		else if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			error = ERROR_DIRECTORY;
		if (error != ERROR_SUCCESS)
		{
			CloseHandle(handle);
			SetLastError(error);
			return false;
		}
		handles.push_back(handle);
		return true;
	}
public:
	// The most recently verified directory; the next path component is opened relative to it.
	HANDLE innermost() const { return handles.empty() ? INVALID_HANDLE_VALUE : handles.back(); }

	~dump_directory_locks()
	{
		for (HANDLE handle : handles)
			CloseHandle(handle);
	}

	bool hold(const std::string& path)
	{
		return accept(CreateFileA(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
			NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL));
	}
	bool hold_child(const std::string& name, decltype(&NtCreateFile) create_file = NtCreateFile);
};

namespace dump_output
{
	// Opens one path component relative to an already verified directory handle. Multi-component names
	// are refused, because without OBJ_DONT_REPARSE their intermediate directories could be redirected.
	inline HANDLE open_no_reparse(HANDLE parent, const char* component, bool directory,
		decltype(&NtCreateFile) create_file = NtCreateFile)
	{
		if (parent == NULL || parent == INVALID_HANDLE_VALUE || component == NULL ||
			component[0] == 0 || strpbrk(component, "\\/:") != NULL)
		{
			SetLastError(ERROR_INVALID_NAME);
			return INVALID_HANDLE_VALUE;
		}
		WCHAR name_buffer[MAX_PATH];
		const int length = MultiByteToWideChar(AreFileApisANSI() ? CP_ACP : CP_OEMCP, MB_ERR_INVALID_CHARS,
			component, -1, name_buffer, MAX_PATH);
		if (length == 0)
			return INVALID_HANDLE_VALUE;
		UNICODE_STRING name = {};
		name.Buffer = name_buffer;
		name.Length = static_cast<USHORT>((length - 1) * sizeof(WCHAR));
		name.MaximumLength = static_cast<USHORT>(length * sizeof(WCHAR));
		OBJECT_ATTRIBUTES attributes = {};
		attributes.Length = sizeof(attributes);
		attributes.RootDirectory = parent;
		attributes.ObjectName = &name;
		attributes.Attributes = OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE;
		IO_STATUS_BLOCK io = {};
		HANDLE file = INVALID_HANDLE_VALUE;
		const auto open = [&]
		{
			return create_file(&file,
				(directory ? FILE_READ_ATTRIBUTES : GENERIC_WRITE | DELETE) | SYNCHRONIZE, &attributes, &io,
				NULL, FILE_ATTRIBUTE_NORMAL, directory ? FILE_SHARE_READ | FILE_SHARE_WRITE : 0,
				directory ? FILE_OPEN : FILE_CREATE,
				(directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE) |
				FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT, NULL, 0);
		};
		NTSTATUS status = open();
		if (status == static_cast<NTSTATUS>(0xc000000dL)) // STATUS_INVALID_PARAMETER
		{
			// Older kernels, such as Windows 8.1 and Server 2012 R2, reject OBJ_DONT_REPARSE itself.
			// A single component has no intermediate directory to redirect, FILE_OPEN_REPARSE_POINT keeps
			// the component itself from being followed, and directories are checked after opening.
			attributes.Attributes = OBJ_CASE_INSENSITIVE;
			file = INVALID_HANDLE_VALUE;
			status = open();
		}
		if (status < 0)
		{
			SetLastError(RtlNtStatusToDosError(status));
			return INVALID_HANDLE_VALUE;
		}
		return file;
	}

	inline HANDLE create_no_reparse(HANDLE parent, const char* component,
		decltype(&NtCreateFile) create_file = NtCreateFile)
	{
		return open_no_reparse(parent, component, false, create_file);
	}
}

inline bool dump_directory_locks::hold_child(const std::string& name, decltype(&NtCreateFile) create_file)
{
	return accept(dump_output::open_no_reparse(innermost(), name.c_str(), true, create_file));
}

inline bool write_new_dump(const char* filename, const unsigned char* data, SIZE_T size,
	decltype(&NtCreateFile) create_file = NtCreateFile)
{
	if (filename == NULL || data == NULL || size == 0)
	{
		fprintf(stderr, "ERROR: No reconstructed image is available to write.\n");
		return false;
	}
	char full_path[MAX_PATH];
	const DWORD length = GetFullPathNameA(filename, MAX_PATH, full_path, NULL);
	if (length == 0 || length >= MAX_PATH)
	{
		fprintf(stderr, "ERROR: Dump path is invalid or exceeds MAX_PATH: '%s'.\n", filename);
		return false;
	}
	const std::string path(full_path);
	SIZE_T root_end;
	if (path.size() >= 3 && path[1] == ':' && path[2] == '\\')
		root_end = 3;
	else if (path.compare(0, 2, "\\\\") == 0 && path.size() > 2 && path[2] != '?' && path[2] != '.')
	{
		const SIZE_T server_end = path.find('\\', 2);
		root_end = server_end == std::string::npos ? std::string::npos : path.find('\\', server_end + 1);
		if (root_end != std::string::npos)
			++root_end;
	}
	else
		root_end = std::string::npos;
	if (root_end == std::string::npos || root_end >= path.size())
	{
		fprintf(stderr, "ERROR: Unsupported dump path: '%s'.\n", filename);
		return false;
	}

	// Keep every parent directory open without delete sharing until creation and writing finish.
	// These handles prevent renames, but cannot prevent in-place reparse-point changes, so each
	// component is opened relative to its verified parent handle instead of by reparsing the full path.
	dump_directory_locks locks;
	if (!locks.hold(path.substr(0, root_end)))
	{
		fprintf(stderr, "ERROR: Cannot secure dump root '%s' (Windows error %lu).\n", filename, GetLastError());
		return false;
	}
	SIZE_T start = root_end;
	for (SIZE_T end = path.find('\\', start); end != std::string::npos; end = path.find('\\', start))
	{
		if (!locks.hold_child(path.substr(start, end - start), create_file))
		{
			const DWORD error = GetLastError();
			fprintf(stderr, "ERROR: Dump directory '%s' %s (Windows error %lu).\n", path.substr(0, end).c_str(),
				error == ERROR_REPARSE_POINT_ENCOUNTERED ? "is a reparse point, which is not allowed" : "cannot be opened",
				error);
			return false;
		}
		start = end + 1;
	}
	HANDLE file = dump_output::create_no_reparse(locks.innermost(), path.c_str() + start, create_file);
	if (file == INVALID_HANDLE_VALUE)
	{
		const DWORD error = GetLastError();
		fprintf(stderr, "ERROR: Cannot create dump '%s'%s (Windows error %lu).\n", filename,
			error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS ? "; existing files are not overwritten" : "",
			error);
		return false;
	}
	SIZE_T offset = 0;
	bool success = true;
	while (offset < size)
	{
		const DWORD count = static_cast<DWORD>((std::min)(size - offset, static_cast<SIZE_T>(MAXDWORD)));
		DWORD written = 0;
		if (!WriteFile(file, data + offset, count, &written, NULL) || written != count)
		{
			fprintf(stderr, "ERROR: Incomplete dump write to '%s' (Windows error %lu).\n", filename, GetLastError());
			success = false;
			break;
		}
		offset += written;
	}
	if (success && !FlushFileBuffers(file))
	{
		fprintf(stderr, "ERROR: Cannot flush dump '%s' (Windows error %lu).\n", filename, GetLastError());
		success = false;
	}
	if (!success)
	{
		FILE_DISPOSITION_INFO disposition = {};
		disposition.DeleteFile = TRUE;
		if (!SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)))
			fprintf(stderr, "ERROR: Cannot remove incomplete dump '%s' (Windows error %lu).\n", filename, GetLastError());
	}
	if (!CloseHandle(file))
	{
		fprintf(stderr, "ERROR: Cannot close dump '%s' (Windows error %lu).\n", filename, GetLastError());
		success = false;
	}
	return success;
}
