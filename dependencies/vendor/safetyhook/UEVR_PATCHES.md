Upstream base
- Repository: `https://github.com/praydog/safetyhook`
- Pinned revision: `b62c7356f3e364209a2ae14489550156d7b58b8b`

UEVR patches
1. `src/allocator.cpp`
   - Prefer ordinary nearby `VirtualAlloc` results first.
   - Only scan executable INT3 sleds if ordinary nearby allocation fails.
   - Reason: some game executables expose writable/protected image padding that is unsafe to reuse for trampolines.
   - An isolated `Allocator::create_private()` pool never falls back to INT3
     padding. KTJL mesh-lifetime hooks opt in; the global/default policy is unchanged.

2. `src/inline_hook.cpp`
   - Fail cleanly if trampoline/intermediary memory cannot be unprotected.
   - Reason: avoid hard crashes while writing trampolines on unusual executable mappings.

3. `src/utility.cpp`, `src/os.windows.cpp`, `include/safetyhook/os.hpp`, `include/safetyhook/utility.hpp`
   - One process-wide lock (`protection_mutex()`) around every "change a page's
     protection, write, put the old protection back" sequence: `unprotect()`
     scopes and `trap_threads()`.
   - Reason: two threads installing hooks at once whose trampolines share a page
     (FINAL FANTASY VII REBIRTH: the XInput 1.3 and the DirectInput hook threads,
     both DLLs within 2 GB of each other). One saved the page's protection while
     the other had it at read/write for its thread trap, then wrote that stale
     value back: the trampoline page stayed non-executable.

4. `src/os.windows.cpp` (trap handler)
   - "Retry" for a fault on a known trap page only while a hook is being
     written. Otherwise an instruction fetch from a page that lost its execute
     right gets that right back and is retried; any other fault is passed on.
   - Reason: traps are never forgotten, so the page from item 3 was retried
     forever - the game froze on injection instead of crashing. Another copy of
     the library (a plugin's) can still leave a page like that.
   - A page repaired that way is retried in place; the thread is not moved by a
     trap record (it was not caught by one).
   - `add_trap()` drops older trap records whose source bytes are the new trap's
     destination. A record left by a destroyed hook, whose trampoline address
     was handed out again, sent a thread entering the new trampoline into the
     old hook's target.
   - Test: `tests/SafetyHookConcurrentInstallTests.cpp`.

Policy
- Do not patch SafetyHook only inside `_deps`.
- Any UEVR-specific hook compatibility fix should land here so builds are reproducible.
