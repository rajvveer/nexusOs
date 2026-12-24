/* For the tests that run kernel code on the build PC (bt_host_test.c, wifi_host_test.c): return addresses as functions and
 * lines, from the symbols beside the program. <windows.h> and the kernel's headers use the same names for different things. */
__declspec(dllimport) void* AddVectoredExceptionHandler(uint32_t first, int32_t (*handler)(void* pointers));
__declspec(dllimport) uint16_t RtlCaptureStackBackTrace(uint32_t skip, uint32_t count, void** trace, uint32_t* hash);
__declspec(dllimport) uint32_t SymSetOptions(uint32_t options);
__declspec(dllimport) int SymInitialize(void* process, const char* path, int invade);
__declspec(dllimport) int SymFromAddr(void* process, uint64_t address, uint64_t* offset, void* symbol);
__declspec(dllimport) int SymGetLineFromAddr64(void* process, uint64_t address, uint32_t* offset, void* line);

static char folder[400];                                                    /* of this program: its symbols are there */
static void places_folder(const char* program) { snprintf(folder, sizeof(folder), "%s", program); for (size_t n = strlen(folder); n && folder[n] != '/' && folder[n] != '\\'; n--) folder[n] = 0; }
static void print_places(void* const* trace, unsigned n) {
    static bool ready; void* self = (void*)(int64_t)-1; if (!ready) { SymSetOptions(0x12); SymInitialize(self, folder, 1); ready = true; }
    for (unsigned i = 0; i < n; i++) {
        struct { uint32_t size, type; uint64_t reserved[2]; uint32_t index, bytes; uint64_t base; uint32_t flags; uint64_t value, address; uint32_t reg, scope, tag, length, capacity; char name[200]; } symbol = {.size = 88, .capacity = 199};
        struct { uint32_t size; void* key; uint32_t number; const char* file; uint64_t address; } line = {.size = 40}; uint64_t offset; uint32_t column;
        if (SymFromAddr(self, (uint64_t)trace[i] - 1, &offset, &symbol) && SymGetLineFromAddr64(self, (uint64_t)trace[i] - 1, &column, &line)) printf("  %s  %s:%u\n", symbol.name, line.file, line.number);
    }
}
