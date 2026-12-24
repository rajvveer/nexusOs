/* device.c also dispatches to unrelated subsystems. A call to any of these
 * entry points during the keyboard, mouse or framebuffer tests is a failure. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
void drm_blob_map_release(uint32_t token) { abort(); }
void drm_blob_map_retain(uint32_t token) { abort(); }
bool drm_blob_mapping(unsigned node, uint64_t offset, uint64_t length, struct input_reader* reader, uint64_t* physical, unsigned* cache, uint32_t* token) { abort(); }
void drm_close(unsigned node, struct input_reader* reader) { abort(); }
void* drm_event_source(unsigned node, const struct input_reader* reader) { abort(); }
int64_t drm_io(unsigned node, uint64_t buffer, uint64_t count, bool write, uint64_t flags, struct input_reader* reader) { abort(); }
int drm_ioctl(unsigned node, uint64_t command, uint64_t argument, struct input_reader* reader, uint64_t flags) { abort(); }
struct memory_file* drm_mapping(unsigned node, uint64_t* offset, uint64_t length, struct input_reader* reader) { abort(); }
int drm_open(unsigned node, uint64_t flags, struct input_reader* reader) { abort(); }
int drm_open_check(void) { abort(); }
uint32_t drm_ready(unsigned node, const struct input_reader* reader) { abort(); }
int64_t drm_seek(unsigned node, uint64_t* position, int64_t offset, uint64_t whence, struct input_reader* reader) { abort(); }
void drm_stat(unsigned node, const struct input_reader* reader, struct linux_stat* stat) { abort(); }
uint64_t hwnode_changed_ns(void) { abort(); }
void hwnode_close(unsigned device, uint64_t flags, struct input_reader* reader) { abort(); }
int64_t hwnode_io(unsigned device, uint64_t buffer, uint64_t count, bool write, uint64_t flags, struct input_reader* reader) { abort(); }
int hwnode_ioctl(unsigned device, uint64_t command, uint64_t argument, struct input_reader* reader, uint64_t flags) { abort(); }
int hwnode_lookup(const char* path) { abort(); }
struct memory_file* hwnode_mapping(unsigned device, uint64_t* offset, uint64_t length, struct input_reader* reader) { abort(); }
void hwnode_open(unsigned device, uint64_t flags, struct input_reader* reader) { abort(); }
int hwnode_open_check(unsigned device, uint64_t flags) { abort(); }
uint32_t hwnode_ready(unsigned device, const struct input_reader* reader) { abort(); }
void* hwnode_source(unsigned device, const struct input_reader* reader) { abort(); }
void hwnode_stat(unsigned device, struct linux_stat* stat) { abort(); }
volatile void* mmio_map(uint64_t physical, uint64_t size, unsigned cache) { abort(); }
void mqueue_device_stat(unsigned device, struct linux_stat* stat) { abort(); }
int mqueue_directory(uint64_t position, struct directory_item* item) { abort(); }
int mqueue_lookup(const char* name) { abort(); }
int64_t native_random_user(uint64_t address, uint64_t length) { abort(); }
void pty_device_stat(unsigned device, struct linux_stat* stat) { abort(); }
int pty_directory(uint64_t position, struct directory_item* item) { abort(); }
int pty_lookup(const char* name) { abort(); }
void* random_event_source(void) { abort(); }
int random_ioctl(uint64_t command, uint64_t argument) { abort(); }
uint32_t random_poll(void) { abort(); }
int64_t random_read_user(uint64_t address, uint64_t length, bool random_device, bool nonblock) { abort(); }
int64_t random_write_user(uint64_t address, uint64_t length) { abort(); }
int rtc_device_ioctl(uint64_t command, uint64_t argument) { abort(); }
void rtc_device_open(struct input_reader* reader) { abort(); }
int rtc_device_open_check(uint64_t flags) { abort(); }
int64_t rtc_device_read(uint64_t buffer, uint64_t count, bool nonblock, struct input_reader* reader) { abort(); }
uint32_t rtc_device_ready(const struct input_reader* reader) { abort(); }
void* rtc_device_source(void) { abort(); }
void shm_device_stat(unsigned device, struct linux_stat* stat) { abort(); }
int shm_directory(uint64_t position, struct directory_item* item) { abort(); }
int shm_lookup(const char* name) { abort(); }
const char* gpu_framebuffer_id(void) { abort(); }
void sound_close(unsigned node, struct input_reader* reader) { abort(); }
int64_t sound_io(unsigned node, uint64_t buffer, uint64_t count, bool write, uint64_t flags, struct input_reader* reader) { abort(); }
int64_t sound_ioctl(unsigned node, uint64_t command, uint64_t argument, uint64_t flags, struct input_reader* reader) { abort(); }
struct memory_file* sound_mapping(unsigned node, uint64_t offset, uint64_t length, const struct input_reader* reader) { abort(); }
void sound_open(unsigned node, struct input_reader* reader, bool container) { abort(); }
int sound_open_check(unsigned node, uint64_t flags) { abort(); }
uint32_t sound_ready(unsigned node, const struct input_reader* reader) { abort(); }
void* sound_source(unsigned node) { abort(); }
void storage_close(unsigned device, uint64_t flags, struct input_reader* reader) { abort(); }
int storage_directory(unsigned device, uint64_t position, struct directory_item* item) { abort(); }
void* storage_event_source(unsigned device, const struct input_reader* reader) { abort(); }
int storage_fsync(unsigned device) { abort(); }
int64_t storage_io(unsigned device, uint64_t buffer, uint64_t count, bool write, uint64_t* position, uint64_t flags, struct input_reader* reader) { abort(); }
int storage_ioctl(unsigned device, uint64_t command, uint64_t argument, struct input_reader* reader, uint64_t flags) { abort(); }
int storage_lookup(const char* path) { abort(); }
void storage_open(unsigned device, uint64_t flags, struct input_reader* reader) { abort(); }
int storage_open_check(unsigned device, uint64_t flags) { abort(); }
bool storage_pollable(unsigned device) { abort(); }
int storage_readlink(unsigned device, char* target, unsigned capacity) { abort(); }
uint32_t storage_ready(unsigned device, const struct input_reader* reader) { abort(); }
int64_t storage_seek(unsigned device, uint64_t* position, int64_t offset, uint64_t whence) { abort(); }
void storage_stat(unsigned device, struct linux_stat* stat) { abort(); }
#pragma clang diagnostic pop
/* mount.c: no mount covers a device's path here. */
const char* mount_virtual_head(const char* path, char* buffer, unsigned size) { (void)buffer; (void)size; return path; }
/* The test's buffers are the program's own memory, not kernel objects with bounds of their own (uaccess.c). */
bool usercopy_check(const void* kernel, uint64_t n, bool to_user) { (void)to_user; return kernel || !n; }
