#ifndef BB_RUNTIME_H
#define BB_RUNTIME_H
#include <stdint.h>
#include <stddef.h>
#ifdef _WIN32
#include "compat_win.h"
/* No signals on Windows: the exception handler resumes the thread in bb_longjmp
 * (gpu/shim/bbport_toggles.h uses the same buffer type). */
typedef bb_jmp_buf sigjmp_buf;
#define sigsetjmp(buffer, save) bb_setjmp(buffer)
#else
#include <setjmp.h>
#endif
/* Recovery point for speculative guest memory reads on this thread (probe.c fault handler). */
extern __thread sigjmp_buf *runtime_fault_recover;
/* AA*100+BB of the only map loaded (2100 = Hunter's Dream), else 0 (runtime_memory.c). */
extern uint32_t runtime_current_map;
/* Loads started: map set resets, i.e. loading screens (runtime_memory.c). */
extern uint32_t runtime_map_loads;
/* The loaded maps' .msb names ("m21_00_00_00"): up to maximum copied, the count returned. */
uint32_t runtime_loaded_maps(char out[][16], uint32_t maximum);
/* The light files the game opened since the load began ("m24_01_00_00_0001"), as above. */
uint32_t runtime_loaded_lights(char out[][24], uint32_t maximum);
/* The light set (a .btl's NNNN) the game last opened for the map (AA*100+BB), -1 before any:
 * the map's state, its time of day. */
int runtime_map_light_set(uint32_t map);
/* The map (AA*100+BB) the player stands in joins the loaded maps when this load did not open
 * its files (it stayed in memory). */
void runtime_hold_map(uint32_t map);
/* The game's loaded image and its size (a patch address A is at start + A - 0x400000). */
void runtime_image_set(const unsigned char *start, uint64_t size);
const unsigned char *runtime_image(uint64_t *size);
/* Restarts the game (in-game settings menu, render resolution change). */
void runtime_restart(void);
/* Quit to Desktop (runtime_services.c, scripts/quit_menu.py): a file the game opens, and the end
 * of a save. */
void runtime_quit_on_open(const char *guest);
void runtime_quit_on_save_done(void);
int runtime_savedata_mounted(void);
#define ABI __attribute__((sysv_abi))
/* Statistics on hot paths (mutex and rwlock calls): each thread counts on its own and adds to
 * the shared total every 256 events, so threads don't all write one cache line on every lock.
 * Reports can be up to 255 per thread short. */
#define RUNTIME_COUNT(total) do { static _Thread_local unsigned pending_; \
    if (++pending_==256) { __atomic_fetch_add(&(total),256,__ATOMIC_RELAXED); pending_=0; } } while (0)
typedef void (ABI *GuestCallback)(void);
void runtime_start(uint64_t capabilities);
uintptr_t runtime_resolve(const char *name, int is_data);
void runtime_report(void);
void runtime_finalize(void *dso);
uintptr_t runtime_mutex_resolve(const char *name);
void runtime_mutex_report(void);
uintptr_t runtime_memory_resolve(const char *name);
void runtime_memory_report(void);
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
const char *runtime_import_name(const char *name);
uintptr_t runtime_rwlock_resolve(const char *name);
void runtime_rwlock_report(void);
void runtime_set_libc_tls(const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_module_tls(uint64_t module, const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_procparam(void *param);
void **runtime_application_heap_api(void);
uintptr_t runtime_thread_resolve(const char *name);
void runtime_thread_report(void);
void runtime_set_main_tls(const void *data, uint64_t filesz, uint64_t memsz, uint64_t align);
void runtime_thread_attach_main(void);
int32_t *runtime_errno(void);
uintptr_t runtime_sema_resolve(const char *name);
void runtime_sema_report(void);
unsigned runtime_sema_waiters(uint32_t id);
uintptr_t runtime_time_resolve(const char *name);
void runtime_content_configure(const uint32_t values[5]);
uintptr_t runtime_content_resolve(const char *name);
void runtime_content_report(void);
typedef struct { const char *name; void *function; } RuntimeExport;
#define RUNTIME_LOOKUP(table, nid) runtime_lookup(table, sizeof(table)/sizeof(*(table)), nid)
const char *runtime_symbol(const char *nid);
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid);
uintptr_t runtime_kernel_resolve(const char *name);
uintptr_t runtime_file_resolve(const char *name);
uintptr_t runtime_services_resolve(const char *name);
void runtime_file_report(void);
void runtime_file_configure(const char *app0, const char *user);
int runtime_file_mount(const char *guest, const char *host);
void runtime_file_unmount(const char *guest);
int runtime_file_translate(const char *guest, char *out, size_t size);
int64_t runtime_file_open(const char *path, int flags, int mode);
int64_t runtime_file_close(int fd);
int64_t runtime_file_read(int fd, void *buffer, uint64_t size);
int64_t runtime_file_pread(int fd, void *buffer, uint64_t size, int64_t offset);
int64_t runtime_file_write(int fd, const void *buffer, uint64_t size);
int64_t runtime_file_lseek(int fd, int64_t offset, int whence);
int64_t runtime_file_stat(const char *path, void *guest_stat);
int64_t runtime_file_fstat(int fd, void *guest_stat);
int64_t runtime_file_getdents(int fd, char *buffer, uint64_t size, int64_t *base);
void runtime_thread_keys_cleanup(void);
/* Guest-visible errno values are FreeBSD's. */
int32_t runtime_guest_errno(int host_errno);
void *runtime_low_map(size_t size, int prot);
/* Windows: reserves the PS4 user address range as a placeholder (no-op elsewhere). */
void runtime_memory_reserve(void);
uintptr_t runtime_ajm_resolve(const char *name);
void runtime_ajm_report(void);
uintptr_t runtime_audio_resolve(const char *name);
void runtime_audio_report(void);
uintptr_t runtime_pad_resolve(const char *name);
void runtime_pad_report(void);
/* SDL's mouse as the PS4 mouse (sceMouseRead): relative motion since the last call, buttons
 * bit 0 left / 1 right / 2 middle. The restored debug menu's GUI windows are mouse-driven. */
void runtime_mouse_sample(int32_t *dx, int32_t *dy, uint32_t *buttons);
uintptr_t runtime_rtc_resolve(const char *name);
const char *runtime_file_user_dir(void);
/* Rebirth at the Doll (runtime_rebirth.c): the loaded game image, the rebirth itself (1 done,
 * 0 refused) and whether the level-up screen gives `level` -> level + 1 for free. */
void runtime_rebirth_set_image(unsigned char *base);
int runtime_rebirth(void);
int runtime_rebirth_free_level(int level);
void runtime_rebirth_closed(void);
/* The Discord status (runtime_discord.c): started once the game image is loaded. */
void runtime_discord_start(unsigned char *base);
void runtime_savedata_configure(const char *title);
uintptr_t runtime_savedata_resolve(const char *name);
void runtime_savedata_report(void);
void runtime_thread_attach_host(const char *name);
#endif
