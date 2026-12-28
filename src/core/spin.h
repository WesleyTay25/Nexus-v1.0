// What a pipeline thread does while it waits: it keeps checking (spins) instead of sleeping, because waking a sleeping thread takes microseconds

#pragma once

namespace Nexus::core{

    // tells the CPU that we are only waiting, so it can save some power. It doesn't give the core to another thread
    inline void spin_pause() noexcept {
#if defined(__aarch64__)
        __asm__ volatile("yield");
#elif defined(__x86_64__)
        __builtin_ia32_pause();
#endif
    }
}
