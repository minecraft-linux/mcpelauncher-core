#pragma once

class CrashHandler {

private:
    static bool hasCrashed;

    static void handleSignal(int signal, void* aptr);
    static void handle_fault(int sig, void *si, void *ucp);
public:
    static void registerCrashHandler();

};