#ifndef TESTS_COMMON_PARENT_PROCESS_H
#define TESTS_COMMON_PARENT_PROCESS_H

// Brings windows.h: include it after the Qt headers.

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#else
#include <unistd.h>
#endif

/* The process that started this one; -1 when the system does not say. */
inline long long parentProcessId()
{
#ifdef _WIN32
    long long parent = -1;
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if( all == INVALID_HANDLE_VALUE ) return -1;
    PROCESSENTRY32W entry;
    entry.dwSize = sizeof entry;
    for( BOOL more = Process32FirstW(all, &entry); more && parent < 0; more = Process32NextW(all, &entry) )
        if( entry.th32ProcessID == GetCurrentProcessId() ) parent = static_cast<long long>(entry.th32ParentProcessID);
    CloseHandle(all);
    return parent;
#else
    return static_cast<long long>(getppid());
#endif
}

#endif
