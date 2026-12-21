# Engineering TODO — Cube Chrootables (`chrootables/` package)

Status as of the 0.14.x line, verified against `chrootables/app.py`, `backend.py`,
`broker.py` and `client.py`. The original review below targeted the legacy
top-level `app.py`/`backend.py`/`broker.py`; that generation has been superseded
by the package, and most of its findings are now either fixed or obsolete.

## Done or obsolete in the package

| Original finding | Status |
| --- | --- |
| 1a/1b Reader-thread death hangs every request | **Obsolete.** The client has no reader thread; it is event-driven (`client.py`), validates every message (`valid_message`), bounds frames/queues, and never waits unboundedly. |
| 2b TOCTOU in config handling | **Fixed.** `backend.py` opens validated files with `O_NOFOLLOW` and `fstat`s descriptors. |
| 2d Environment passthrough | **Fixed.** `PATH` is pinned explicitly in `backend.py`. |
| 2e Unbounded output accumulation | **Fixed.** `client.py` caps frames (8 MiB), queue (16 MiB), messages and decode bytes per tick; `broker.py` caps request size and nesting. |
| 3a Import reconciliation | **Fixed.** The package imports cleanly and owns a single protocol module pair (`broker.py` / `client.py`). |
| 4 Output coalescing | **Fixed.** Output events are batched per drain tick (`pending_chunks`) instead of one signal per line. |
| 1c "Lock store" doesn't stop running root work | **Obsolete.** Locking is now authentication-based: the writable helper exists only while the sudo session lives, and `writable` gates mutations in `broker.py`. |
| 2a Arbitrary user-chosen manager binary as root | **Obsolete.** The manager-binary architecture is gone; the root helper is the package's own `broker.py`, launched via `authenticate.py`. |
| 3d Cancellation is SIGTERM-only | **Fixed.** Retired transports escalate terminate → kill (`client.py`), and in-operation cancel goes through `Store.cancel_operation`. |
| 1e Rename migration | **Moot.** There is no rename feature; only delete eviction remains (see below). |

## Remaining work

1. **Protocol version handshake (was 3b).** `broker.py` sends `ready` without a
   version. Add `"v": 1` and have the client reject mismatches with a clear
   message, so a stale helper from an old install fails loudly instead of
   misparsing.
2. **Duplicate request ids (was 3c).** The broker never checks whether an
   already-active id arrives again; a replayed id would orphan the first job's
   handle. Reject duplicates while the original is still in flight.
3. **Settings eviction on delete (was 1e, delete half).** On successful
   workspace delete, the per-workspace keys under
   `sessions/<store-hash>/<name>/…` (notes, isolation flags, shared folder) and
   the favorites entry survive. A recreated workspace with the same name
   silently inherits the old one's settings. Evict them in the delete `done`
   path.
4. **Polling discipline (was 4).** The 6 s inventory poll runs while `busy` and
   while the store is locked, re-triggering error paths each cycle. Gate
   `_poll_timer` on `not busy and not store_locked`.
5. **Close-while-busy dialog (was 4).** `closeEvent` flatly refuses while an
   operation runs. Offer *cancel operation and close* (cancel, then close when
   the operation finishes) versus *keep waiting*.
6. **Determinate progress (was 4, deferred).** Phase text already streams from
   the engine (`CHROOTABLE_EVENT` stages), but the stage vocabulary lives in the
   engine binary, not Python. A stepped bar needs a stage→weight mapping agreed
   with `chrootable-manager`; until then the indeterminate bar + phase text +
   elapsed timer stay.
7. **Legacy cleanup.** The top-level `app.py`/`backend.py`/`broker.py` are
   unreferenced by tests, packaging and docs; remove them once nothing else
   imports them.
