// Two threads installing inline hooks at the same time, whose trampolines
// share a page, must leave every trampoline executable.
//
// Found with FINAL FANTASY VII REBIRTH (2026-12-17): the XInput 1.3 hook thread
// and the DirectInput hook thread installed their hooks in the same
// millisecond. xinput1_3.dll and dinput8.dll were within 2 GB of each other, so
// both trampolines came from one page. One thread saved that page's protection
// while the other had it switched to read/write for its thread trap, and wrote
// that stale value back afterwards: the page stayed non-executable. The game
// thread then entered the trampoline, faulted, and the trap handler - which
// answers "retry" for any fault on a page it knows - retried forever. The game
// froze on injection with no crash.
//
// 1. concurrent installs leave every trampoline page executable;
// 2. a trampoline page that did lose its execute right (another copy of the
//    library in a plugin can still do that) is repaired by the handler instead
//    of being retried forever.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include <Windows.h>

#include <safetyhook.hpp>

namespace {
int g_failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++g_failures;
        std::printf("FAILED: %s\n", what);
    }
}

// A block of tiny functions made at run time: `mov eax, imm32; ret`, 16 bytes
// apart. The 5-byte mov is exactly what an E9 hook replaces.
constexpr size_t kStride = 16;

uint8_t* make_targets(size_t count, uint32_t first_value) {
    auto* block = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, count * kStride, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));

    if (block == nullptr) {
        return nullptr;
    }

    std::memset(block, 0xCC, count * kStride);

    for (size_t i = 0; i < count; ++i) {
        auto* fn = block + i * kStride;
        const uint32_t value = first_value + static_cast<uint32_t>(i);
        fn[0] = 0xB8;
        std::memcpy(fn + 1, &value, sizeof(value));
        fn[5] = 0xC3;
    }

    return block;
}

int __declspec(noinline) replacement() {
    return -1;
}

bool is_executable_page(const void* address) {
    MEMORY_BASIC_INFORMATION mbi{};

    if (VirtualQuery(address, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) {
        return false;
    }

    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) != 0;
}

void concurrent_installs_keep_trampolines_executable() {
    constexpr size_t kThreads = 8;
    constexpr size_t kHooksPerThread = 400;

    std::vector<uint8_t*> blocks(kThreads);
    std::vector<std::vector<safetyhook::InlineHook>> hooks(kThreads);

    for (size_t t = 0; t < kThreads; ++t) {
        blocks[t] = make_targets(kHooksPerThread, static_cast<uint32_t>(t * 100000));
        check(blocks[t] != nullptr, "target block allocated");
        hooks[t].reserve(kHooksPerThread);
    }

    if (g_failures != 0) {
        return;
    }

    std::atomic<bool> go{false};
    std::atomic<size_t> failed_creates{0};
    std::vector<std::thread> threads;

    for (size_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            for (size_t i = 0; i < kHooksPerThread; ++i) {
                auto hook = safetyhook::create_inline(blocks[t] + i * kStride, &replacement);

                if (!hook) {
                    failed_creates.fetch_add(1);
                    continue;
                }

                hooks[t].emplace_back(std::move(hook));
            }
        });
    }

    go.store(true, std::memory_order_release);

    for (auto& thread : threads) {
        thread.join();
    }

    check(failed_creates.load() == 0, "every hook was created");

    size_t not_executable = 0;

    for (const auto& per_thread : hooks) {
        for (const auto& hook : per_thread) {
            if (!is_executable_page(hook.original<const void*>())) {
                ++not_executable;
            }
        }
    }

    if (not_executable != 0) {
        std::printf("  %zu trampolines are on a page without execute rights\n", not_executable);
    }

    check(not_executable == 0, "concurrent installs leave every trampoline page executable");

    // Only when the pages are fine: the originals still answer their own value
    // (an unrepaired page would hang this thread in the trap handler).
    if (not_executable == 0) {
        bool values_ok = true;

        for (size_t t = 0; t < kThreads; ++t) {
            for (size_t i = 0; i < hooks[t].size(); ++i) {
                const auto expected = static_cast<int>(t * 100000 + i);

                if (hooks[t][i].call<int>() != expected) {
                    values_ok = false;
                }
            }
        }

        check(values_ok, "every original still returns its own value through its trampoline");
    }
}

void handler_repairs_a_trampoline_page_left_without_execute() {
    auto* block = make_targets(1, 4242);
    check(block != nullptr, "target block allocated");

    if (block == nullptr) {
        return;
    }

    auto hook = safetyhook::create_inline(block, &replacement);
    check(static_cast<bool>(hook), "hook created");

    if (!hook) {
        return;
    }

    // What the race (or another copy of the library) leaves behind.
    DWORD old{};
    const auto* trampoline = hook.original<uint8_t*>();
    check(VirtualProtect(const_cast<uint8_t*>(trampoline), 1, PAGE_READWRITE, &old) != FALSE,
        "trampoline page set to read/write");

    std::atomic<int> result{0};
    std::atomic<bool> done{false};

    std::thread caller{[&] {
        result.store(hook.call<int>());
        done.store(true, std::memory_order_release);
    }};

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);

    while (!done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    if (!done.load(std::memory_order_acquire)) {
        // The caller is spinning in the trap handler; it cannot be joined.
        std::printf("FAILED: a call through a non-executable trampoline page never returned (trap handler livelock)\n");
        std::fflush(stdout);
        TerminateProcess(GetCurrentProcess(), 1);
    }

    caller.join();
    check(result.load() == 4242, "the call through the repaired trampoline returns the original's value");
    check(is_executable_page(trampoline), "the handler made the trampoline page executable again");
}
} // namespace

int main() {
    concurrent_installs_keep_trampolines_executable();

    if (g_failures == 0) {
        handler_repairs_a_trampoline_page_left_without_execute();
    }

    if (g_failures != 0) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }

    std::printf("safetyhook concurrent install tests passed\n");
    return 0;
}
