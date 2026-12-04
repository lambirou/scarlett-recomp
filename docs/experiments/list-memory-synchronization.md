# Command-list memory synchronization

The newer console list ABI places 32-bit and 64-bit bottom-of-pipe value writes
at slots 71 and 72. Slots 73 and 74 wait on 32-bit and 64-bit memory values.
`X2W_D3D12_LIST_MEMORY_SYNC=1` enables the experimental render-mode
implementation for literal value writes, memory waits and timestamps at their
recorded command positions.

A private desktop fence gate places the operation on its native queue. A
leading wait blocks later work on that queue while another queue can reach
its producer. A trailing write waits for earlier GPU work and any required
copied UAV writeback before publishing the value. The queue's subsequent
capture, retirement and guest fence signals follow the gate. Gates retain
their fences until the desktop queue completes their retirement signal.

Slot 72 flag 1 resolves the native queue timestamp in that queue's frequency
domain. Flag 2 converts the same GPU sample to raw QPC time using desktop
clock calibration. The timestamp is copied to guest memory after the
submission completes. Timestamp-only submissions need no desktop queue wait,
and the guest fence completion path drains ready timestamps before publishing
its value. Unknown write flags or unavailable timestamp readbacks are logged
and omit only the affected timestamp write.

A wait after work closes the current native fragment and gates its continuation.
A literal write followed by more work closes a fragment and publishes after
that fragment and its required readbacks. Each native fragment stays alive
through the allocator's queue fences. An open desktop query across a cut is
refused. A submission can refresh selected CPU inputs when all its memory
waits are already satisfied and their mapped identities and values remain
stable through staging and the native gate. Before sampling, the submitter
gives earlier runtime gates on its own queue up to 16 ms to publish. An
unresolved gate at that point refuses this call before any CPU snapshot.
The caller can submit the closed recording again. Native queue waits and
producer fences still order the ensuing GPU copy.

A preceding write that overlaps a wait's word prevents a premature
refresh. A submission with no selected CPU input span can keep its usual
native waits. An unsatisfied wait with selected CPU inputs requires deferred
refresh. A later producer on the same native queue cannot bypass an earlier unsatisfied wait.
The diagnostic identifies a later same-address writer when that conflict is
visible. The switch is off by default.

For a single leading `greater_equal` wait, an advance after staging can be
accepted if the selected input bytes still match their snapshots on the
original physical pages. With `X2W_D3D12_LIST_MEMORY_LATE_REFRESH=1`, the shim
can also refresh changed pages from one read-only CPU source after the native
queue reaches the wait. It checks the backing generation and physical pages,
requires earlier users on other queues to retire, and copies only the changed
pages. A worker observes the internal copy fence and checks the marker again
before releasing the native consumer. The native arrival also establishes that
earlier fragments have finished reading the old contents. The path rejects a
repair when a recorded cross-list copy dependency references the same buffer.
Another recording can register additional read windows on that buffer while
the consumer waits. The proof covers the original submitted spans and their
backing generation, so an added window alone leaves the proof valid.
If the producer advances the same marker during the copy, the worker keeps
the consumer gated and checks the next published version within the same
bounded retry window. A backward marker or changed mapping fails validation.

The opt-in cross-list indirect copy path records copied destination spans
with their producer submission and completion point. A recorded consumer
must still have the same exact coverage at submission. A preceding producer
on its own queue passes the order check. A producer on a different queue
must already have completed. The internal CPU upload queue reports the
exact destination spans it overwrites. An overlapping overwrite, a failed
tracking fence or a retired resource invalidates the affected proof.

```powershell
cmake --build --preset dev --target startup_list_memory_sync startup_ordered_indirect_copy
ctest --preset dev --no-tests=error -V -R '^(startup_list_memory_sync_.*|startup_ordered_indirect_copy)$'
```

The WARP fixture submits an unsatisfied consumer before its producer, holds
the producer behind a real desktop fence, and resets the consumer while its
old submission is pending. It checks that the guest fences remain incomplete
while held and that both marker widths publish without overwriting adjacent
storage. A later write on the wait's own queue stays blocked until a CPU
store meets the wait. The fixture checks `copy → wait → copy` and
`copy → write → copy`, and a pair of queues where the first submitted list
depends on a prefix of the other list whose continuation waits in return. It
also checks GPU and system timestamps around a copy and an unknown flag. The
refresh fixture verifies a real copied backing, validation of both waits,
a 32-bit prefix write that overlaps a 64-bit wait, and a same-queue marker
advancing from 2 to 3 with both unchanged and freshly published CPU input. A
second case advances the marker from 4 to 5 while changing the input behind
an explicit queue wait. The GPU copy must read the new bytes after late
refresh. Replacing the physical page with one containing identical bytes
must still refuse the consumer. A split recording checks the old value before
the wait and the new value after it. A separate native WARP case registers an
unrelated read page while the wait is armed and checks the original page's
GPU value and upload size. The readvance case moves the marker again during
the first repair and requires the last value in the GPU readback. The CPU
fixtures check clock conversion, exact copy coverage, fragment-specific
completion, and invalidation.
