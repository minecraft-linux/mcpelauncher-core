#include <mcpelauncher/crash_handler.h>

#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <csignal>
#include <cxxabi.h>
#include <execinfo.h>
#include <mcpelauncher/linker.h>
#include <thread>
#include <mcpelauncher/patch_utils.h>


bool CrashHandler::hasCrashed = false;

void CrashHandler::handleSignal(int signal, void *aptr) {
    printf("Signal %i received\n", signal);

    struct sigaction act;
    act.sa_handler = nullptr;
    sigemptyset(&act.sa_mask);
    act.sa_flags = 0;
    sigaction(SIGSEGV, &act, 0);
    sigaction(SIGABRT, &act, 0);
    sigaction(SIGFPE, &act, 0);
    sigaction(SIGBUS, &act, 0);
    sigaction(SIGILL, &act, 0);

    if (hasCrashed)
        return;
    hasCrashed = true;

    // Workaround against application freeze while dumping stacktrace
    // stop app from bouncing more than one sec. on crash macOS x86_64
    std::thread([signal](){
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        printf("Backtrace or dumping stack hung up, aborting\n");
        printf("Signal Number %d\n", signal);
        fflush(stdout);
        _Exit(signal);
    }).detach();

#if defined(__x86_64__) && defined(__APPLE__)
    // called by more detailed signalhandler with correct stack address
    void** ptr = (void**)aptr;
#else
    void** ptr = &aptr;
#endif
    void *array[25];
    int count = backtrace(array, 25);
    char **symbols = backtrace_symbols(array, count);
    char *nameBuf = (char*) malloc(256);
    size_t nameBufLen = 256;
    printf("Backtrace elements: %i\n", count);
    for (int i = 0; i < count; i++) {
        if (symbols[i] == nullptr) {
            printf("# %i unk [%4p]\n", i, array[i]);
            continue;
        }
        if (symbols[i][0] == '[') { // unknown symbol
            Dl_info symInfo;
            if (linker::dladdr(array[i], &symInfo)) {
                int status = 0;
                nameBuf = abi::__cxa_demangle(symInfo.dli_sname, nameBuf, &nameBufLen, &status);
                printf("# %i LINKER %s+%p in %s+0x%4p [0x%4p]\n", i, nameBuf, (void *) ((size_t) array[i] - (size_t) symInfo.dli_saddr), symInfo.dli_fname, (void *) ((size_t) array[i] - (size_t) symInfo.dli_fbase), array[i]);
                continue;
            }
        }
        printf("# %i %s\n", i, symbols[i]);
    }
    printf("Dumping stack...\n");
    for (int i = 0; i < 1000; i++) {
        void* pptr = *ptr;
        Dl_info symInfo;
        if (pptr && linker::dladdr(pptr, &symInfo)) {
            int status = 0;
            nameBuf = abi::__cxa_demangle(symInfo.dli_sname, nameBuf, &nameBufLen, &status);
            printf("# %i LINKER %s+%p in %s+%4p [%4p]\n", i, nameBuf, (void *) ((size_t) pptr - (size_t) symInfo.dli_saddr), symInfo.dli_fname, (void *) ((size_t) pptr - (size_t) symInfo.dli_fbase), pptr);
        }
        ptr++;
    }
    printf("program failed with unix signal number: %d\n", signal);
    fflush(stdout);
    _Exit(signal);
}

#if defined(__linux__) && defined(__x86_64__)
// x86 register numbers to gregs indices
static const int gregIndex[] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
                                REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};

// Decodes `mov disp8(%base), %dst` (REX.W 8B /r, mod 01, no SIB)
static bool decodeLoad(const uint8_t* p, uint8_t disp, int& dst, int& base) {
    uint8_t rex = p[0], modrm = p[2];
    if((rex & 0xf8) != 0x48 || p[1] != 0x8b || (modrm & 0xc0) != 0x40 || (modrm & 7) == 4 || p[3] != disp)
        return false;
    dst = ((modrm >> 3) & 7) | ((rex & 4) << 1);
    base = (modrm & 7) | ((rex & 1) << 3);
    return true;
}
#endif

void CrashHandler::handle_fault(int sig, void *si, void *ucp) {
#ifdef __APPLE__
    ucontext_t *uc = (ucontext_t*)ucp;
#ifdef __aarch64__
    if(sig == SIGSEGV) {
        unsigned char *p = (unsigned char *)uc->uc_mcontext->__ss.__pc;

        // Known crash pattern on arm64 26.70 just before loading screen
        // This is caused by encrypted random bytes in static data segment
        // CAUSE B8 0A 40 F9                   ldr    x24, [x21, #0x10]
        // ....
        // PC    16 23 42 A9                   ldp    x22, x8, [x24, #0x20]
        auto result = PatchUtils::patternSearch("?? 0A 40 F9", (size_t)p - 40, 40);
        if(result && PatchUtils::patternSearch("?? ?? 42 A9", (size_t)p, 4)) {
            auto instr = *(uint32_t*)result;
            // Extract Rn (bits [9:5]) -> e.g., 21 for x21
            uint8_t base_reg_num = (instr >> 5) & 0x1F;
            if (base_reg_num <= 30) {
                auto val = (void*)uc->uc_mcontext->__ss.__x[base_reg_num];
                memset(val, 0, 64);
                uc->uc_mcontext->__ss.__pc = (uintptr_t)result;
                return;
            }
        }
    }
    handleSignal(sig, (void**)uc->uc_stack.ss_sp);
#elif defined(__x86_64__)
    unsigned char *p = (unsigned char *)uc->uc_mcontext->__ss.__rip;
    if (p && *p == 0x64) {
        *p = 0x65;
    } else if (p && *p == 0x65) {
    } else {
        handleSignal(sig, (void**)uc->uc_stack.ss_sp);
    }
#endif
#elif defined(__linux__) && defined(__x86_64__)
    auto& regs = ((ucontext_t*)ucp)->uc_mcontext.gregs;
    auto rsp = (uint8_t*)regs[REG_RSP];
    if(sig == SIGSEGV) {
        auto pc = (uint8_t*)regs[REG_RIP];

        // Known crash pattern on x86_64 26.70 just before loading screen
        // This is caused by encrypted random bytes in static data segment
        // CAUSE 4D 8B 77 10                   mov    0x10(%r15), %r14
        // ....
        // PC    4D 8B 66 20                   mov    0x20(%r14), %r12
        Dl_info info;
        int dst, ptrReg, objReg;
        if(linker::dladdr(pc, &info) && decodeLoad(pc, 0x20, dst, ptrReg) && ptrReg >= 0 && ptrReg <= sizeof(gregIndex)) {
            uint64_t ptr = regs[gregIndex[ptrReg]];
            for(auto i = pc - 4; i >= pc - 40; i--) {
                if(decodeLoad(i, 0x10, dst, objReg) && dst == ptrReg && objReg >= 0 && objReg <= sizeof(gregIndex)) {
                    auto obj = (uint8_t*)regs[gregIndex[objReg]];
                    if(*(uint64_t*)(obj + 0x10) != ptr) {
                        break;
                    }
                    memset(obj, 0, 64);
                    regs[REG_RIP] = (greg_t)i;
                    return;
                }
            }
        }
    }
    handleSignal(sig, rsp);
#elif defined(__linux__) && defined(__aarch64__)
    ucontext_t *uc = (ucontext_t*)ucp;
    if (sig == SIGSEGV) {
        unsigned char *p = (unsigned char *)uc->uc_mcontext.pc;

        // Known crash pattern on arm64 26.70 just before loading screen
        // CAUSE B8 0A 40 F9                   ldr    x24, [x21, #0x10]
        // PC    16 23 42 A9                   ldp    x22, x8, [x24, #0x20]
        auto result = PatchUtils::patternSearch("?? 0A 40 F9", (size_t)p - 40, 40);
        if (result && PatchUtils::patternSearch("?? ?? 42 A9", (size_t)p, 4)) {
            auto instr = *(uint32_t*)result;
            // Extract Rn (bits [9:5]) -> e.g., 21 for x21
            uint8_t base_reg_num = (instr >> 5) & 0x1F;
            if (base_reg_num <= 30) {
                auto val = (void*)uc->uc_mcontext.regs[base_reg_num];
                memset(val, 0, 64);
                uc->uc_mcontext.pc = (uintptr_t)result;
                return;
            }
        }
    }
    handleSignal(sig, (void**)uc->uc_stack.ss_sp);
#endif
}

void CrashHandler::registerCrashHandler() {
    struct sigaction act;
    sigemptyset(&act.sa_mask);
#if (defined(__x86_64__) || defined(__aarch64__)) && defined(__APPLE__) || defined(__linux__) && defined(__x86_64__)
    act.sa_sigaction = (decltype(act.sa_sigaction)) handle_fault;
    act.sa_flags = SA_SIGINFO;
#else
    act.sa_handler = (void (*)(int)) handleSignal;
    act.sa_flags = 0;
#endif
    sigaction(SIGSEGV, &act, 0);
    sigaction(SIGABRT, &act, 0);
    sigaction(SIGFPE, &act, 0);
    sigaction(SIGBUS, &act, 0);
    sigaction(SIGILL, &act, 0);
    
    // Ignore SIGTRAP of 1.16.100.51++
    // ToDo find all debugbreaks
    {
        struct sigaction act;
        sigemptyset(&act.sa_mask);
        act.sa_handler = SIG_IGN;
        act.sa_flags = 0;
        sigaction(SIGTRAP, &act, 0);
        // Android app processes ignore SIGPIPE; the game sends without MSG_NOSIGNAL
        // and macOS can return EPIPE even for unconnected UDP sockets
        sigaction(SIGPIPE, &act, 0);
#if defined(__APPLE__)
        // Try to ignore this for macOS 10.12 and older and Minecraft 1.16.230+
        // macOS 12.3 bug reports, crash with sigsys
        sigaction(SIGSYS, &act, 0);
#endif
    }
}
