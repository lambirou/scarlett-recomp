#pragma once

#include <windows.h>
#include <cstddef>

// Return the other live addresses so the graphics shim can exclude
// independently backed GPU writers before binding a snapshot.
inline constexpr std::size_t x2w_xmem_tracked_views = 4;

struct X2WXMemSnapshotAliases {
    struct Span {
        ULONG_PTR address;
        SIZE_T bytes;
    };
    Span* spans;
    std::size_t capacity;
    std::size_t count{};
    BOOL tracked{};
};

// A null destination queries aliases without copying or committing memory.
using X2WXMemReadSnapshot = BOOL (WINAPI*)(void*, ULONG_PTR, SIZE_T, BOOL, X2WXMemSnapshotAliases*);

inline constexpr SIZE_T x2w_xmem_snapshot_query_limit = 64;
struct X2WXMemSnapshotQuery {
    ULONG_PTR address;
    SIZE_T bytes;
    X2WXMemSnapshotAliases aliases;
    BOOL valid;
    ULONG64 lease{};
    BOOL lease_matches{};
};
// TRUE means the batch was processed. Each query reports its own validity.
// A nonzero lease requests an identity check for an aligned full-page query.
using X2WXMemQuerySnapshots = BOOL (WINAPI*)(X2WXMemSnapshotQuery*, SIZE_T, BOOL);

using X2WXMemMappedRunTail = SIZE_T (WINAPI*)(ULONG_PTR);
inline constexpr SIZE_T x2w_xmem_writeback_page_bytes = 65536;
// Capture page identities with a null callback. A non-null callback runs
// while the captured physical pages still occupy the range.
using X2WXMemWritebackScope = BOOL (WINAPI*)(ULONG_PTR, SIZE_T, ULONG64*, SIZE_T, void (*)(void*), void*);
