#include "test_support.h"
#include "dump_output.h"
#include <winioctl.h>

static void new_output_roundtrip()
{
	temporary_file output;
	require(DeleteFileA(output.path) != 0, "output fixture removal failed");
	const std::vector<unsigned char> expected = {1, 2, 3, 4, 5};
	require(write_new_dump(output.path, expected.data(), expected.size()), "new dump creation failed");
	require(output.read() == expected, "new dump contents differ");
}

static void existing_output_unchanged()
{
	temporary_file output;
	const std::vector<unsigned char> expected = {1, 2, 3};
	output.write(expected);
	const unsigned char replacement = 9;
	require(!write_new_dump(output.path, &replacement, 1), "existing dump was overwritten");
	require(output.read() == expected, "existing dump changed");
}

static void invalid_output_rejected()
{
	const unsigned char data = 1;
	require(!write_new_dump("\\\\.\\NUL", &data, 1), "device path accepted");
	require(!write_new_dump(NULL, &data, 1), "null output accepted");
}

static unsigned int native_create_calls = 0;
static NTSTATUS native_failure = 0;
static bool native_directory = false;

static NTSTATUS NTAPI checked_native_create(PHANDLE file, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes,
	PIO_STATUS_BLOCK io, PLARGE_INTEGER allocation, ULONG file_attributes, ULONG sharing,
	ULONG disposition, ULONG options, PVOID ea, ULONG ea_size)
{
	++native_create_calls;
	require(file != NULL && io != NULL && allocation == NULL, "native creation output parameters changed");
	require(attributes->RootDirectory == reinterpret_cast<HANDLE>(static_cast<uintptr_t>(42)),
		"creation did not retain the verified parent handle");
	require(attributes->Attributes == (native_create_calls == 1 ?
		OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE : OBJ_CASE_INSENSITIVE),
		"creation does not try to reject reparses atomically first");
	const std::wstring name(attributes->ObjectName->Buffer, attributes->ObjectName->Length / sizeof(WCHAR));
	require(name == L"file name.exe" &&
		attributes->ObjectName->MaximumLength == attributes->ObjectName->Length + sizeof(WCHAR),
		"parent-relative Unicode name changed");
	require(access == ((native_directory ? FILE_READ_ATTRIBUTES : GENERIC_WRITE | DELETE) | SYNCHRONIZE) &&
		sharing == (native_directory ? FILE_SHARE_READ | FILE_SHARE_WRITE : 0) &&
		disposition == (native_directory ? FILE_OPEN : FILE_CREATE) &&
		options == ((native_directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE) |
			FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT) &&
		file_attributes == FILE_ATTRIBUTE_NORMAL && ea == NULL && ea_size == 0,
		"native creation weakened exclusive, synchronous file creation");
	return native_failure;
}

static void native_output_fail_closed()
{
	const HANDLE root = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(42));
	// Exercise API failures, not an attacker-controlled filesystem or a race.
	for (bool directory : {false, true})
	{
		native_directory = directory;
		for (NTSTATUS status : {static_cast<NTSTATUS>(0xc000050bL), static_cast<NTSTATUS>(0xc0000022L),
			static_cast<NTSTATUS>(0xc000000dL)})
		{
			native_failure = status;
			native_create_calls = 0;
			const HANDLE result = directory ?
				dump_output::open_no_reparse(root, "file name.exe", true, checked_native_create) :
				dump_output::create_no_reparse(root, "file name.exe", checked_native_create);
			require(result == INVALID_HANDLE_VALUE, "native create failure was ignored");
			// Only an invalid parameter, which older kernels return for OBJ_DONT_REPARSE, is retried.
			const unsigned int expected_calls = status == static_cast<NTSTATUS>(0xc000000dL) ? 2 : 1;
			require(native_create_calls == expected_calls && GetLastError() == RtlNtStatusToDosError(status),
				"native failure was retried unexpectedly or not propagated");
		}
	}
}

static void native_output_requires_single_component()
{
	native_create_calls = 0;
	const HANDLE root = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(42));
	for (const char* path : {"", "\\absolute", "/absolute", "C:\\absolute", "file:stream", "nested\\file", "nested/file"})
		require(dump_output::create_no_reparse(root, path, checked_native_create) == INVALID_HANDLE_VALUE,
			"native output name was not limited to one component");
	require(dump_output::create_no_reparse(NULL, "file", checked_native_create) == INVALID_HANDLE_VALUE &&
		dump_output::create_no_reparse(INVALID_HANDLE_VALUE, "file", checked_native_create) == INVALID_HANDLE_VALUE &&
		dump_output::create_no_reparse(root, NULL, checked_native_create) == INVALID_HANDLE_VALUE,
		"invalid native creation arguments accepted");
	require(native_create_calls == 0, "invalid native name reached the filesystem");
}

// Emulates kernels that predate OBJ_DONT_REPARSE: unknown attribute bits fail the whole call.
static NTSTATUS NTAPI old_kernel_create(PHANDLE file, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes,
	PIO_STATUS_BLOCK io, PLARGE_INTEGER allocation, ULONG file_attributes, ULONG sharing,
	ULONG disposition, ULONG options, PVOID ea, ULONG ea_size)
{
	if (attributes->Attributes & OBJ_DONT_REPARSE)
		return static_cast<NTSTATUS>(0xc000000dL);
	return NtCreateFile(file, access, attributes, io, allocation, file_attributes, sharing,
		disposition, options, ea, ea_size);
}

struct directory_fixture
{
	temporary_file root;
	const std::string nested, target, output, redirected;
	directory_fixture() : nested(std::string(root.path) + "\\nested directory"),
		target(std::string(root.path) + "\\target"), output(nested + "\\file.bin"), redirected(target + "\\file.bin")
	{
		require(DeleteFileA(root.path) && CreateDirectoryA(root.path, NULL) &&
			CreateDirectoryA(nested.c_str(), NULL) && CreateDirectoryA(target.c_str(), NULL),
			"temporary directory creation failed");
	}
	~directory_fixture()
	{
		DeleteFileA(output.c_str());
		DeleteFileA(redirected.c_str());
		RemoveDirectoryA(nested.c_str());
		RemoveDirectoryA(target.c_str());
		RemoveDirectoryA(root.path);
	}
	// Converts the empty nested directory to a junction in place, as a hostile process could.
	bool redirect_nested() const
	{
		WCHAR wide_target[MAX_PATH];
		if (!MultiByteToWideChar(CP_ACP, 0, target.c_str(), -1, wide_target, MAX_PATH))
			return false;
		const std::wstring substitute = std::wstring(L"\\??\\") + wide_target;
		const USHORT bytes = static_cast<USHORT>(substitute.size() * sizeof(WCHAR));
		// Mount point layout: tag, data length, reserved, name offsets and lengths, then both names.
		std::vector<unsigned char> buffer(16 + bytes + 2 * sizeof(WCHAR));
		const DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
		const USHORT header[] = {static_cast<USHORT>(buffer.size() - 8), 0, 0, bytes,
			static_cast<USHORT>(bytes + sizeof(WCHAR)), 0};
		memcpy(buffer.data(), &tag, sizeof(tag));
		memcpy(buffer.data() + sizeof(tag), header, sizeof(header));
		memcpy(buffer.data() + 16, substitute.data(), bytes);
		const HANDLE handle = CreateFileA(nested.c_str(), GENERIC_WRITE,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
			FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
		if (handle == INVALID_HANDLE_VALUE)
			return false;
		DWORD returned = 0;
		const BOOL converted = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, buffer.data(),
			static_cast<DWORD>(buffer.size()), NULL, 0, &returned, NULL);
		CloseHandle(handle);
		return converted != FALSE;
	}
};

static const decltype(&NtCreateFile) kernels[] = {NtCreateFile, old_kernel_create};

static void nested_output_roundtrip()
{
	for (const auto kernel : kernels)
	{
		directory_fixture directory;
		const unsigned char data[] = {1, 2, 3};
		require(write_new_dump(directory.output.c_str(), data, sizeof(data), kernel), "nested dump creation failed");
		const unsigned char replacement = 9;
		require(!write_new_dump(directory.output.c_str(), &replacement, 1, kernel), "nested dump was overwritten");
		file_stream input(const_cast<char*>(directory.output.c_str()));
		unsigned char read[sizeof(data)] = {};
		SIZE_T count = 0;
		require(input.read(0, sizeof(read), read, &count) && count == sizeof(data) &&
			memcmp(data, read, sizeof(data)) == 0, "nested output contents changed");
	}
}

static void junction_output_rejected()
{
	for (const auto kernel : kernels)
	{
		directory_fixture directory;
		require(directory.redirect_nested(), "junction creation failed");
		const unsigned char data = 1;
		require(!write_new_dump(directory.output.c_str(), &data, 1, kernel), "dump followed a junction");
		require(GetFileAttributesA(directory.redirected.c_str()) == INVALID_FILE_ATTRIBUTES,
			"dump was written through a junction");
	}
}

static const directory_fixture* swapped_directory = NULL;
static decltype(&NtCreateFile) swapped_kernel = NULL;
static bool swap_succeeded = false;

static NTSTATUS NTAPI swap_before_create(PHANDLE file, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes,
	PIO_STATUS_BLOCK io, PLARGE_INTEGER allocation, ULONG file_attributes, ULONG sharing,
	ULONG disposition, ULONG options, PVOID ea, ULONG ea_size)
{
	// Every parent has been verified by the time the dump file itself is created.
	if (disposition == FILE_CREATE && !swap_succeeded)
		swap_succeeded = swapped_directory->redirect_nested();
	return swapped_kernel(file, access, attributes, io, allocation, file_attributes, sharing,
		disposition, options, ea, ea_size);
}

static void swapped_output_directory_rejected()
{
	for (const auto kernel : kernels)
	{
		directory_fixture directory;
		swapped_directory = &directory;
		swapped_kernel = kernel;
		swap_succeeded = false;
		const unsigned char data = 1;
		const bool written = write_new_dump(directory.output.c_str(), &data, 1, swap_before_create);
		swapped_directory = NULL;
		require(swap_succeeded, "directory was not replaced during the write");
		require(!written && GetFileAttributesA(directory.redirected.c_str()) == INVALID_FILE_ATTRIBUTES,
			"dump was redirected by a directory replaced after verification");
	}
}

void append_output_tests(std::vector<test_case>& tests)
{
	tests.emplace_back("output-new-file", new_output_roundtrip);
	tests.emplace_back("output-preserve-existing", existing_output_unchanged);
	tests.emplace_back("output-invalid-path", invalid_output_rejected);
	tests.emplace_back("output-native-fail-closed", native_output_fail_closed);
	tests.emplace_back("output-native-single-component", native_output_requires_single_component);
	tests.emplace_back("output-nested-file", nested_output_roundtrip);
	tests.emplace_back("output-junction-rejected", junction_output_rejected);
	tests.emplace_back("output-swapped-directory-rejected", swapped_output_directory_rejected);
}
