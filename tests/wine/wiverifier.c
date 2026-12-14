/* NexusOS games round: an empty DLL to be loaded under the name verifier.dll.
 * Chromium (and every program built on it: the Steam client's steamwebhelper.exe, Electron and CEF programs) starts
 * a stack sampling profiler in each of its processes, which suspends the main thread, reads its registers and resumes
 * it ten times a second - except when a module called verifier.dll (Microsoft's Application Verifier) is loaded:
 * base::StackSamplingProfiler::IsSupportedForCurrentPlatform() then returns false. Loaded through AppInit_DLLs this
 * stub switches the profiler off without touching the program.
 *   zig cc -target x86_64-windows-gnu -shared -nostdlib -e DllMain wiverifier.c -lkernel32 -o verifier.dll */
#include <windows.h>

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void* reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(instance);
    return TRUE;
}
