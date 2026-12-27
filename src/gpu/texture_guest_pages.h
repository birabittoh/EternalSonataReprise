#pragma once

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <cstdint>

namespace eternalsonata::texture_pages {

// Verify an existing readback watch without temporarily unprotecting it.
// An uncommitted page is not an armed page, even if it is inaccessible.
inline bool WatchIntact(const uint8_t* start, size_t bytes) {
  if (!start || !bytes)
    return false;
  uintptr_t cursor = reinterpret_cast<uintptr_t>(start);
  const uintptr_t end = cursor + bytes;
  if (end <= cursor)
    return false;
  while (cursor < end) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &info, sizeof(info)) ||
        info.State != MEM_COMMIT || info.Protect != PAGE_NOACCESS)
      return false;
    const uintptr_t next = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
    if (next <= cursor)
      return false;
    cursor = next;
  }
  return true;
}

inline bool Readable(DWORD protection) {
  constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                             PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
  return (protection & readable) != 0 && (protection & PAGE_GUARD) == 0;
}

inline bool Writable(DWORD protection) {
  constexpr DWORD writable =
      PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
  return (protection & writable) != 0 && (protection & PAGE_GUARD) == 0;
}

// VirtualQuery walks to the end of the protection region, which can run
// many MiB past a tiny texture. Check only the requested pages when already
// resident. Never cache these answers across a guest free or protection change.
template <bool RequireWrite = false>
inline bool ResidentAccess(const uint8_t* start, uint64_t bytes) {
#if PSAPI_VERSION >= 2
  if (!start || !bytes || bytes > (4ull << 20))
    return false;
  static const uintptr_t page_size = [] {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    return uintptr_t(info.dwPageSize);
  }();
  const uintptr_t address = reinterpret_cast<uintptr_t>(start);
  const uintptr_t end = address + bytes;
  if (end <= address)
    return false;
  uintptr_t cursor = address - address % page_size;
  constexpr DWORD kBatch = 64;
  PSAPI_WORKING_SET_EX_INFORMATION pages[kBatch];
  while (cursor < end) {
    const DWORD count = DWORD(std::min<uintptr_t>(kBatch, 1 + (end - cursor - 1) / page_size));
    for (DWORD i = 0; i < count; ++i) {
      pages[i].VirtualAddress = reinterpret_cast<void*>(cursor);
      pages[i].VirtualAttributes.Flags = 0;
      cursor += page_size;
    }
    if (!QueryWorkingSetEx(GetCurrentProcess(), pages, DWORD(count * sizeof(pages[0]))))
      return false;
    for (DWORD i = 0; i < count; ++i) {
      const auto& page = pages[i].VirtualAttributes;
      if (!page.Valid)
        return false;
      const DWORD protection = DWORD(page.Win32Protection);
      if (!(RequireWrite ? Writable(protection) : Readable(protection)))
        return false;
    }
  }
  return true;
#else
  return false;
#endif
}

// A nonresident page may still be committed. Fall back to the original walk
// for any uncertain result, preserving the exact readable prefix on failures.
inline uint64_t ReadableBytes(const uint8_t* start, uint64_t bytes) {
  if (!start || !bytes)
    return 0;
  if (ResidentAccess(start, bytes))
    return bytes;
  const uint8_t* cursor = start;
  const uint8_t* end = start + bytes;
  while (cursor < end) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(cursor, &info, sizeof(info)) || info.State != MEM_COMMIT ||
        !Readable(info.Protect))
      break;
    cursor = static_cast<const uint8_t*>(info.BaseAddress) + info.RegionSize;
  }
  return cursor > end ? bytes : uint64_t(cursor - start);
}

}  // namespace eternalsonata::texture_pages
#endif  // _WIN32
