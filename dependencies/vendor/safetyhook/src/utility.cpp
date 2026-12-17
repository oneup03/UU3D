#include "safetyhook/os.hpp"

#include "safetyhook/utility.hpp"

namespace safetyhook {
bool is_executable(uint8_t* address) {
    return vm_is_executable(address);
}

std::recursive_mutex& protection_mutex() {
    // Never destroyed: hooks torn down during process exit still lock it.
    static auto* mutex = new std::recursive_mutex{};
    return *mutex;
}

// An UnprotectMemory that still has its address owns one level of
// protection_mutex(), taken by unprotect() on the thread that also destroys it.
void UnprotectMemory::release() {
    if (m_address != nullptr) {
        [[maybe_unused]] const auto restored = vm_protect(m_address, m_size, m_original_protection);
        m_address = nullptr;
        protection_mutex().unlock();
    }
}

UnprotectMemory::~UnprotectMemory() {
    release();
}

UnprotectMemory::UnprotectMemory(UnprotectMemory&& other) noexcept {
    *this = std::move(other);
}

UnprotectMemory& UnprotectMemory::operator=(UnprotectMemory&& other) noexcept {
    if (this != &other) {
        release();
        m_address = other.m_address;
        m_size = other.m_size;
        m_original_protection = other.m_original_protection;
        other.m_address = nullptr;
        other.m_size = 0;
        other.m_original_protection = 0;
    }

    return *this;
}

std::optional<UnprotectMemory> unprotect(uint8_t* address, size_t size) {
    if (address == nullptr || size == 0) {
        return std::nullopt;
    }

    // Held until the returned object puts the protection back.
    protection_mutex().lock();

    auto old_protection = vm_protect(address, size, VM_ACCESS_RWX);

    if (!old_protection) {
        protection_mutex().unlock();
        return std::nullopt;
    }

    return UnprotectMemory{address, size, old_protection.value()};
}

} // namespace safetyhook