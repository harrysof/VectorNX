/* main.c -- Vector (Nekki) Nintendo Switch wrapper entry point.
 *
 * Unity 2022.3.62f2 (7670c08855a9) / IL2CPP, arm64-v8a.
 *
 * Loads libmain + libunity + libil2cpp, resolves their imports against native
 * Switch implementations, and drives the lifecycle the Java UnityPlayer normally
 * runs:
 *
 *   JNI_OnLoad -> initJni -> recreate GFX -> surface changed -> resume/focus
 *   -> nativeRender loop -> nativeApplicationUnload -> nativeDone
 *
 * The UnityPlayer natives are recovered BY NAME from libunity's RegisterNatives
 * table (jni_fake.c: jni_lookup_unity_native), so no fragile per-function offsets
 * are needed for the lifecycle. The offsets in vector_entrypoints.h are a
 * cross-check and are used by the patch/diagnostic code.
 *
 * Forked from the MIT-licensed SoLoader lineage via badpiggies_nx
 * (colorsheep_nx / laytonbmr_nx / vln_nx). The memory/heap/overcommit
 * scaffolding is inherited; Vector-specific deltas are the identity/config,
 * the license patch, and the eventual FMOD/OpenSL and input modules.
 *
 * This project contains no game code and no game assets.
 */
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <unistd.h>
#include <time.h>
#include <stdio.h>
#include <sys/stat.h>
#include <switch.h>
#include <SDL2/SDL.h>

#include "config.h"
#include "libc_shim.h"
#include "util.h"
#include "error.h"
#include "so_util.h"
#include "imports.h"
#include "jni_fake.h"
#include "android_native_unity.h"
#include "opensles.h"
#include "vector_entrypoints.h"
#include "unity_input_hook.h"
#include "vector_patches.h"
#include "nx_fonts.h"
#include "asset_pack.h"
#include "diag.h"
#include "perf.h"

#define DATA_ROOT  GAME_HOME
#define LIB_MAIN   "libmain.so"
#define LIB_UNITY  "libunity.so"
#define LIB_IL2CPP "libil2cpp.so"

/* unity_glue.c */
void unity_environment_init(const char *data_root);

static void *heap_so_base = NULL;
static size_t heap_so_limit = 0;

/* mmap arena (consumed by mmap_fake/munmap_fake in libc_shim.c). */
void  *g_mmap_arena_base = NULL;
size_t g_mmap_arena_size = 0;
int    g_overcommit      = 0;
u64    g_alias_base = 0, g_alias_size = 0;
unsigned g_oc_heap_mb = 0, g_oc_freed_mb = 0;
int      g_oc_hint_map = 0, g_oc_hint_unmap = 0;
unsigned g_oc_alias_mb = 0;
void    *g_oc_win = NULL;
int      g_oc_probe_tried = 0, g_oc_shrink_tried = 0;
extern int oc_arena_init(void *window, size_t window_bytes, void *pool, size_t pool_bytes);
unsigned g_oc_probe_rc = 0, g_oc_shrink_rc = 0;
unsigned long g_oc_win_addr = 0;
u64      g_oc_sysres = 0;

so_module main_mod, unity_mod, il2cpp_mod;

/* Strong override of nx_crash_handler.c's weak stub: name addresses that fall
 * inside our loaded .so images (creport can't, since they aren't real modules). */
int crash_resolve_module(uintptr_t addr, char *name_out, size_t name_cap, uintptr_t *base_out) {
  const struct { const char *n; so_module *m; } mods[] = {
    { "libmain.so", &main_mod }, { "libunity.so", &unity_mod }, { "libil2cpp.so", &il2cpp_mod },
  };
  for (unsigned i = 0; i < sizeof(mods)/sizeof(*mods); i++) {
    uintptr_t b = (uintptr_t)mods[i].m->load_virtbase;
    if (b && addr >= b && addr < b + mods[i].m->load_size) {
      snprintf(name_out, name_cap, "%s", mods[i].n);
      *base_out = b;
      return 1;
    }
  }
  return 0;
}

extern uintptr_t g_il2cpp_base;       /* libc_shim.c: GC stop-the-world bridge */
extern size_t    g_il2cpp_size;       /* libc_shim.c: bounds guard for the same */
extern void      nx_slow_open_dump(void);
extern uint64_t  nx_stat_read_ticks, nx_stat_read_bytes;
extern uint64_t  nx_stat_open_ticks;
extern void nx_sd_flush(void);        /* libc_shim.c: periodic SD commit       */

/* audio warmup gate for opensles.c (frames since boot) */
static volatile uint32_t g_frame_count = 0;
uint32_t port_frame_count(void) { return g_frame_count; }

/* libunity ~18M + libil2cpp ~61M + relocated segments/BSS. */
#define SO_REGION_BYTES (320u * 1024 * 1024)

/* ==========================================================================
 * Inherited memory/heap/overcommit scaffolding (MIT, via badpiggies_nx).
 * ========================================================================== */
static void *oc_find_stack_window(size_t want, size_t *out_size) {
  *out_size = 0;
  u64 sbase = 0, ssize = 0;
  svcGetInfo(&sbase, InfoType_StackRegionAddress, CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&ssize, InfoType_StackRegionSize,    CUR_PROCESS_HANDLE, 0);
  if (!sbase || !ssize) return NULL;
  u64 end = sbase + ssize, a = sbase, best_a = 0, best_l = 0;
  int holes = 0, mapped = 0;
  while (a < end) {
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, a))) break;
    u64 ms = mi.addr, me = mi.addr + mi.size;
    if (me <= a) break;
    if (mi.type == MemType_Unmapped) {
      u64 hs = ms < sbase ? sbase : ms, he = me > end ? end : me;
      if (he > hs) {
        if (he - hs > best_l) { best_l = he - hs; best_a = hs; }
        if (holes < 8)
          debugPrintf("[oc] stack hole %d: %p .. %p (%u MB)\n",
                      holes++, (void *)hs, (void *)he, (unsigned)((he - hs) >> 20));
      }
    } else mapped++;
    a = me;
  }
  debugPrintf("[oc] stack scan: base=%p size=%u MB, %d holes, %d mapped spans, largest=%u MB\n",
              (void *)sbase, (unsigned)(ssize >> 20), holes, mapped, (unsigned)(best_l >> 20));
  if (!best_a) return NULL;
  u64 aligned = (best_a + (MMAP_ARENA_ALIGN - 1)) & ~(MMAP_ARENA_ALIGN - 1);
  if (aligned >= best_a + best_l) return NULL;
  u64 avail = ((best_a + best_l) - aligned) & ~(MMAP_ARENA_ALIGN - 1);
  if (!avail) return NULL;
  if (avail > want) avail = want;
  *out_size = avail;
  return (void *)aligned;
}

static int overcommit_setup(void *addr, size_t size, size_t so_zone,
                            void **out_addr, size_t *out_fake) {
  (void)addr; (void)size; (void)so_zone; (void)out_addr; (void)out_fake;
  g_oc_hint_map   = envIsSyscallHinted(0x2c);
  g_oc_hint_unmap = envIsSyscallHinted(0x2d);
  svcGetInfo(&g_alias_base, InfoType_AliasRegionAddress, CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&g_alias_size, InfoType_AliasRegionSize,    CUR_PROCESS_HANDLE, 0);
  g_oc_alias_mb = (unsigned)(g_alias_size >> 20);
  svcGetInfo(&g_oc_sysres, InfoType_SystemResourceSizeTotal, CUR_PROCESS_HANDLE, 0);
  return 0;   /* no system resource -> svcMapPhysicalMemory unusable; heap-backed */
}

void __libnx_initheap(void) {
  void *addr;
  size_t size = 0;
  size_t mem_available = 0, mem_used = 0;

  if (envHasHeapOverride()) {
    addr = envGetHeapOverrideAddr();
    size = envGetHeapOverrideSize();
  } else {
    svcGetInfo(&mem_available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    if (mem_available > mem_used + 0x200000)
      size = (mem_available - mem_used - 0x200000) & ~0x1FFFFF;
    if (size == 0)
      size = 0x2000000 * 16;
    Result rc = svcSetHeapSize(&addr, size);
    if (R_FAILED(rc))
      diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
  }

  const size_t MB = 1024 * 1024;
  size_t so_zone = SO_REGION_BYTES;
  if (so_zone > size / 2)
    so_zone = size / 2;

  extern char *fake_heap_start;
  extern char *fake_heap_end;

  void *oc_addr; size_t oc_fake;
  if (overcommit_setup(addr, size, so_zone, &oc_addr, &oc_fake)) {
    fake_heap_start = (char *)oc_addr;
    fake_heap_end   = (char *)oc_addr + oc_fake;
    heap_so_base    = (void *)ALIGN_MEM((uintptr_t)oc_addr + oc_fake, 0x1000);
    heap_so_limit   = so_zone;
    return;
  }

  const size_t big_align    = MMAP_ARENA_ALIGN;
  const size_t newlib_floor = 384 * MB;
  size_t arena_sz = MMAP_ARENA_RESERVE;
  size_t fake_heap_size;

  if (size > so_zone + big_align + newlib_floor + 256 * MB) {
    size_t avail = size - so_zone - big_align - newlib_floor;
    if (arena_sz > avail) arena_sz = avail & ~(big_align - 1);
    fake_heap_size = size - so_zone - arena_sz - big_align;
  } else {
    fake_heap_size = (size > so_zone) ? size - so_zone : size / 2;
    arena_sz = 0;
  }

  fake_heap_start = (char *)addr;
  fake_heap_end   = (char *)addr + fake_heap_size;

  heap_so_base  = (void *)ALIGN_MEM((uintptr_t)addr + fake_heap_size, 0x1000);
  heap_so_limit = so_zone;

  if (arena_sz) {
    g_mmap_arena_base = (void *)ALIGN_MEM((uintptr_t)heap_so_base + so_zone, big_align);
    g_mmap_arena_size = arena_sz;
  }
}

static void check_syscalls(void) {
  if (!envIsSyscallHinted(0x77)) fatal_error("svcMapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x78)) fatal_error("svcUnmapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x73)) fatal_error("svcSetProcessMemoryPermission is unavailable.");
  if (envGetOwnProcessHandle() == INVALID_HANDLE) fatal_error("Own process handle is unavailable.");
}

/* ==========================================================================
 * Vector data layout and module load.
 * ========================================================================== */
static int data_file_present(const char *rel) {
  char path[768];
  snprintf(path, sizeof path, "%s/%s", DATA_ROOT, rel);
#if VEC_ASSET_PACK
  if (asset_pack_active()) {
    uint64_t size = 0, ino = 0;
    int directory = 0;
    if (asset_pack_stat_path_info(path, &size, &ino, &directory)) return 1;
  }
#endif
  struct stat st;
  return stat(path, &st) == 0;
}

static void check_data(void) {
  const char *libs[] = {
    LIB_MAIN, LIB_UNITY, LIB_IL2CPP,
  };
  const char *assets[] = {
    "assets/bin/Data/globalgamemanagers",
    "assets/bin/Data/level0",
    "assets/bin/Data/level1",
    "assets/bin/Data/level2",
    "assets/bin/Data/sharedassets0.assets",
    "assets/bin/Data/Managed/Metadata/global-metadata.dat",
    "assets/bin/Data/boot.config",
  };
  char path[768];
  struct stat st;
  for (unsigned i = 0; i < sizeof(libs)/sizeof(*libs); i++) {
    snprintf(path, sizeof path, "%s/%s", DATA_ROOT, libs[i]);
    if (stat(path, &st) < 0)
      fatal_error("Missing data file:\n%s\nCheck your SD card layout (see README.md).\n"
                  "Run tools/stage_sd.py to assemble it from your own APK.", libs[i]);
  }
  for (unsigned i = 0; i < sizeof(assets)/sizeof(*assets); i++) {
    if (!data_file_present(assets[i]))
      fatal_error("Missing game data:\n%s\nProvide either the loose assets tree or "
                  "a valid assets.nxpack + assets.nxidx pair (see README.md).", assets[i]);
  }
}

static int load_module(so_module *mod, const char *name) {
  char path[768];
  snprintf(path, sizeof path, "%s/%s", DATA_ROOT, name);
  if (so_load(mod, path, heap_so_base, heap_so_limit) < 0)
    return -1;
  size_t used = ALIGN_MEM(mod->load_size, 0x1000);
  heap_so_base = (char *)heap_so_base + used;
  heap_so_limit -= used;
  crx_resolve_imports(mod);
  return 0;
}

/* engine entry points (resolved by name from RegisterNatives, post-JNI_OnLoad) */
static fn_initJni  Unity_initJni;
static fn_gfxstate Unity_nativeRecreateGfxState;
static fn_v        Unity_nativeSendSurfaceChanged;
static fn_z        Unity_nativeRender;
static fn_v        Unity_nativeResume;
static fn_vz       Unity_nativeFocusChanged;
static fn_z        Unity_nativeDone;
static fn_v        Unity_nativeApplicationUnload;
static fn_inject   Unity_nativeInjectEvent;   /* resolved for the input phase */

static AppletHookCookie g_applet_cookie;
static void nx_applet_hook(AppletHookType hook, void *param) {
  (void)param;
  if (hook == AppletHookType_OnFocusState || hook == AppletHookType_OnExitRequest) {
    perf_request_flush();   /* worker writes the RAM ring; never the game thread */
    nx_sd_flush();
  }
}

/* The engine's native UnityChoreographer thread never starts on this port (its
 * constructor start event is not signalled), but the frame limiter at
 * libunity+0x5E1588 waits for the counter it is supposed to advance. Pulse the
 * same counter the thread's tick (0x60B9BC) would update, using the loader's
 * pthread shims exactly like the working Phigros frame-pacing pulse:
 *
 *   mutex  libunity+0x104B190
 *   cond   libunity+0x104B1B8
 *   count  libunity+0x104B1E8
 *   stamp  libunity+0x104B1F0 / previous 0x104B1F8
 */
extern int pthread_mutex_lock_fake(pthread_mutex_t **uid);
extern int pthread_mutex_unlock_fake(pthread_mutex_t **uid);
extern int pthread_cond_broadcast_fake(pthread_cond_t **cnd);

static void nx_choreo_tick(void) {
  uintptr_t ub = (uintptr_t)unity_mod.load_virtbase;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
  pthread_mutex_t **mtx  = (pthread_mutex_t **)(ub + 0x104B190);
  pthread_cond_t  **cond = (pthread_cond_t  **)(ub + 0x104B1B8);
  volatile uint64_t *counter = (volatile uint64_t *)(ub + 0x104B1E8);
  volatile uint64_t *stamp   = (volatile uint64_t *)(ub + 0x104B1F0);
  volatile uint64_t *prev    = (volatile uint64_t *)(ub + 0x104B1F8);
  if (pthread_mutex_lock_fake(mtx) != 0) return;
  *prev = *stamp;
  *stamp = now;
  ++*counter;
  pthread_cond_broadcast_fake(cond);
  pthread_mutex_unlock_fake(mtx);
  static int logged;
  if (!logged) {
    logged = 1;
    debugPrintf("[vsync] native frame counter pulse armed (count=%llu)\n",
                (unsigned long long)*counter);
  }
}

/* Force Unity's managed frame-rate limit to match the window swap interval.
 *
 * The engine's native pacing is disabled by vector_patches.c (Swappy and the
 * UnityChoreographer wait), so the only thing that can cap the player is
 * Application.targetFrameRate -- and Unity's Android player defaults that to
 * 30 when the game has not assigned it. The exact same signature strings are
 * used by the lcgo port through il2cpp_resolve_icall, so this needs no
 * libil2cpp offsets. Re-asserted periodically because a quality-level change
 * or scene load can reapply the player default underneath us. */
typedef void  *(*vec_resolve_icall_fn)(const char *);
typedef void   (*vec_set_int_fn)(int);
typedef int    (*vec_get_int_fn)(void);

#if VEC_FORCE_FPS
static void vec_force_graphics_settings(void) {
  static vec_set_int_fn set_tfr, set_vsync, set_aa;
  static vec_get_int_fn get_aa;
  static int resolved, aa_logged;
  if (!resolved) {
    resolved = 1;
    vec_resolve_icall_fn resolve =
        (vec_resolve_icall_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_resolve_icall");
    if (resolve) {
      set_tfr = (vec_set_int_fn)resolve(
          "UnityEngine.Application::set_targetFrameRate(System.Int32)");
      set_vsync = (vec_set_int_fn)resolve(
          "UnityEngine.QualitySettings::set_vSyncCount(System.Int32)");
      set_aa = (vec_set_int_fn)resolve(
          "UnityEngine.QualitySettings::set_antiAliasing(System.Int32)");
      get_aa = (vec_get_int_fn)resolve(
          "UnityEngine.QualitySettings::get_antiAliasing()");
    }
    debugPrintf("[fps] managed overrides: targetFrameRate=%p vSyncCount=%p "
                "antiAliasing=%p/%p\n",
                (void *)set_tfr, (void *)set_vsync,
                (void *)set_aa, (void *)get_aa);
  }
  /* Hard-locked 60. Re-asserted every second below; a quality change or a
   * scene load can otherwise put Unity's mobile 30 fps default back. */
  if (set_tfr)   set_tfr(60);
  if (set_vsync) set_vsync(1);

  /* MSAA is the biggest fill-rate cost at 1280x720. Setting QualitySettings'
   * antiAliasing to 0 makes Unity drop the multisampled target and its resolve;
   * 4x MSAA can cost more than the entire 60 Hz headroom on this GPU. Re-check
   * because a quality-level change or scene load can restore the game value. */
  if (!config.msaa && set_aa) {
    if (get_aa) {
      const int aa = get_aa();
      if (aa != 0) {
        set_aa(0);
        if (!aa_logged) {
          aa_logged = 1;
          debugPrintf("[gfx] anti-aliasing %d -> 0 (msaa=0)\n", aa);
        }
      } else if (!aa_logged) {
        aa_logged = 1;
        debugPrintf("[gfx] anti-aliasing already 0 (msaa=0)\n");
      }
    } else if (!aa_logged) {
      aa_logged = 1;
      set_aa(0);
      debugPrintf("[gfx] anti-aliasing forced 0 (getter unavailable)\n");
    }
  } else if (config.msaa && !aa_logged) {
    aa_logged = 1;
    if (get_aa) debugPrintf("[gfx] anti-aliasing %d (msaa=1, left alone)\n", get_aa());
  }
}
#else
static void vec_force_graphics_settings(void) { }
#endif

/* ---------------------------------------------------------------- game mode */
/* Vector's build settings contain exactly three scenes:
 *   Assets/Scenes/Preloader.unity
 *   Assets/Scenes/UI.unity
 *   Assets/Scenes/Level.unity
 * The UI scene is the persistent menu/HUD; the Level scene is loaded for
 * gameplay and owns LevelSceneController. Finding that active object is a
 * stable gameplay marker that does not depend on screen contents.
 *
 * SceneManager.GetActiveScene() is not available in this stripped build (the
 * game never calls it), so use GameObject.Find. If Find was stripped too, the
 * probe logs that and leaves the existing gameplay gestures in place. */
typedef void *(*vec_find_object_fn)(void *name);

/* The game assembly is Root.dll (ScriptingAssemblies.json), and
 * LevelSceneController is in the global namespace. Resolve its System.Type so
 * the probe does not depend on the GameObject's name surviving a rename.
 * These are the standard libil2cpp C exports. */
static void *vec_level_controller_type(void) {
  static int tried;
  static void *type;
  if (tried) return type;
  tried = 1;

  void *(*domain_get)(void) =
      (void *(*)(void))so_try_find_addr_rx(&il2cpp_mod, "il2cpp_domain_get");
  void *(*assembly_open)(void *, const char *) =
      (void *(*)(void *, const char *))so_try_find_addr_rx(
          &il2cpp_mod, "il2cpp_domain_assembly_open");
  void *(*assembly_image)(void *) =
      (void *(*)(void *))so_try_find_addr_rx(&il2cpp_mod, "il2cpp_assembly_get_image");
  void *(*class_from_name)(void *, const char *, const char *) =
      (void *(*)(void *, const char *, const char *))so_try_find_addr_rx(
          &il2cpp_mod, "il2cpp_class_from_name");
  void *(*class_get_type)(void *) =
      (void *(*)(void *))so_try_find_addr_rx(&il2cpp_mod, "il2cpp_class_get_type");
  void *(*type_get_object)(void *) =
      (void *(*)(void *))so_try_find_addr_rx(&il2cpp_mod, "il2cpp_type_get_object");

  if (!domain_get || !assembly_open || !assembly_image ||
      !class_from_name || !class_get_type || !type_get_object) {
    debugPrintf("[mode] il2cpp type API unavailable\n");
    return NULL;
  }

  void *domain = domain_get();
  static const char *assemblies[] = { "Root", "Root.dll" };
  for (int i = 0; i < 2 && !type; i++) {
    void *assembly = assembly_open(domain, assemblies[i]);
    if (!assembly) continue;
    void *image = assembly_image(assembly);
    if (!image) continue;
    void *klass = class_from_name(image, "", "LevelSceneController");
    if (!klass) klass = class_from_name(image, "UI", "LevelSceneController");
    if (klass) type = type_get_object(class_get_type(klass));
  }
  debugPrintf("[mode] LevelSceneController type=%p\n", type);
  return type;
}

static volatile int g_gameplay_mode = 1;   /* default: existing gestures */
static void vec_probe_game_mode(void) {
  static vec_find_object_fn find;
  static void *(*find_type)(void *);
  static int (*scene_count)(void);
  static void *level_name, *track_name, *level_type;
  static int resolved, last = -1, stable;
  if (!resolved) {
    resolved = 1;
    vec_resolve_icall_fn resolve =
        (vec_resolve_icall_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_resolve_icall");
    if (resolve) {
      find = (vec_find_object_fn)resolve(
          "UnityEngine.GameObject::Find(System.String)");
      find_type = (void *(*)(void *))resolve(
          "UnityEngine.Object::FindObjectOfType(System.Type)");
      scene_count = (int (*)(void))resolve(
          "UnityEngine.SceneManagement.SceneManager::GetSceneCount()");
      if (!scene_count)
        scene_count = (int (*)(void))resolve(
            "UnityEngine.SceneManagement.SceneManager::get_sceneCount()");
    }
    typedef void *(*vec_string_new_fn)(const char *);
    vec_string_new_fn string_new =
        (vec_string_new_fn)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_string_new");
    if (string_new) level_name = string_new("LevelSceneController");
    if (string_new) track_name = string_new("Track");
    level_type = vec_level_controller_type();
    debugPrintf("[mode] probe: typeFind=%p type=%p nameFind=%p sceneCount=%p\n",
                (void *)find_type, level_type, (void *)find, (void *)scene_count);
  }
  int gameplay = -1;
  if (find_type && level_type) {
    gameplay = (find_type(level_type) != NULL);
  } else if (find && level_name) {
    gameplay = (find(level_name) != NULL);
    if (!gameplay && track_name) gameplay = (find(track_name) != NULL);
  }
  if (gameplay < 0) return;
  if (gameplay != last) { last = gameplay; stable = 0; return; }
  if (++stable < 2) return;
  if (gameplay != g_gameplay_mode) {
    g_gameplay_mode = gameplay;
    debugPrintf("[mode] %s (sceneCount=%d)\n",
                gameplay ? "gameplay" : "menu",
                scene_count ? scene_count() : -1);
  }
}
int vec_gameplay_mode(void) { return g_gameplay_mode; }

int main(int argc, char *argv[]) {
  (void)argc; (void)argv;
  socketInitializeDefault();
  cpu_boost(1);   /* FastLoad: scene/asset parsing is CPU-heavy during boot */
  debugPrintf("[boot] === vector_nx %s start (Unity 2022.3.62f2) ===\n", VECTOR_VERSION);

  /* CWD fix: title-override leaves cwd at the .nro folder or SD root; Unity reads
   * many files via relative paths, so chdir into DATA_ROOT. */
  {
    char cwd[256] = {0};
    getcwd(cwd, sizeof cwd);
    int rc = chdir(DATA_ROOT);
    struct stat st;
    int reach_meta = stat("assets/bin/Data/Managed/Metadata/global-metadata.dat", &st) == 0;
    int reach_data = stat("assets/bin/Data/globalgamemanagers", &st) == 0;
    debugPrintf("[boot] cwd '%s' -> chdir(%s)=%d; reachable(rel): metadata=%d ggm=%d\n",
                cwd, DATA_ROOT, rc, reach_meta, reach_data);
  }

  /* config.txt -- created with defaults on first run. */
  {
    const char *cfg = DATA_ROOT "/" CONFIG_NAME;
    if (read_config(cfg) != 0) write_config(cfg);
    /* Keep boot logging on until the first presented frames, even when the
     * play setting is log=0. Memory setup, module load, patch guards and the
     * first JNI calls are exactly what a black-screen report needs; the
     * per-frame chatter is what we want gone. main.c applies config.log at
     * frame 2, after the engine is live. */
  }

  /* Start the low-priority sdmc commit worker before the game can write a
   * save/pref/analytics file. Without it, the first close() of a written file
   * pays a full filesystem commit on the game thread. */
  nx_sd_async_init();

  check_syscalls();
  debugPrintf("[boot] syscalls ok\n");
  {
    extern char *fake_heap_start, *fake_heap_end;
    debugPrintf("[boot] mem: newlib=%u MB, mmap arena=%u MB @ %p (align=%u MB)\n",
                (unsigned)((fake_heap_end - fake_heap_start) / (1024 * 1024)),
                (unsigned)(g_mmap_arena_size / (1024 * 1024)), g_mmap_arena_base,
                (unsigned)(MMAP_ARENA_ALIGN >> 20));
    u64 tot = 0, used = 0;
    svcGetInfo(&tot,  InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize,  CUR_PROCESS_HANDLE, 0);
    debugPrintf("[boot] phys: total=%u MB used=%u MB free=%u MB\n",
                (unsigned)(tot >> 20), (unsigned)(used >> 20), (unsigned)((tot - used) >> 20));
  }

  /* Stack-region overcommit arena. Any failure -> heap-backed arena. */
  {
    void *pool = NULL;
    size_t winsz = 0;
    void *win = oc_find_stack_window(OC_WINDOW_BYTES, &winsz);
    VirtmemReservation *rv = NULL;
    if (win && winsz) {
      virtmemLock();
      rv = virtmemAddReservation(win, winsz);
      virtmemUnlock();
    }
    if (win && rv && winsz) {
      pool = memalign(0x1000, OC_POOL_BYTES);
      if (pool && oc_arena_init(win, winsz, pool, OC_POOL_BYTES))
        debugPrintf("[oc] ARMED: window %u MB @ %p, pool %u MB @ %p\n",
                    (unsigned)(winsz >> 20), win, (unsigned)(OC_POOL_BYTES >> 20), pool);
      else
        debugPrintf("[oc] DISABLED: pool=%p init failed -> heap-backed only\n", pool);
    } else {
      debugPrintf("[oc] DISABLED: no usable stack hole -> heap-backed only\n");
    }
  }

  /* Vector is landscape. The internal target is configurable (default 960x540)
   * and the compositor upscales it to the panel. Touch/HID scaling is derived
   * from these values, so a resolution change stays consistent. */
  screen_width  = (config.render_width  >= 640) ? config.render_width  : VEC_FORCE_SCREEN_W;
  screen_height = (config.render_height >= 360) ? config.render_height : VEC_FORCE_SCREEN_H;

  /* Handheld performance mode (opt-in, handheld_quality=0): the GPU budget at
   * 1280x720 is ~11-12 ms of usable time (the rest is present/compositor cost),
   * and heavy scenes need 12-16 ms. 960x540 is the fallback when 720p cannot
   * hold 60 even with MSAA off. Docked mode always honors the config. */
  const AppletOperationMode _mode = appletGetOperationMode();
  if (_mode == AppletOperationMode_Handheld && !config.handheld_quality &&
      (screen_width > VEC_FORCE_SCREEN_W || screen_height > VEC_FORCE_SCREEN_H)) {
    debugPrintf("[gfx] handheld performance mode: %dx%d -> %dx%d "
                "(set handheld_quality=1 for the configured size)\n",
                screen_width, screen_height, VEC_FORCE_SCREEN_W, VEC_FORCE_SCREEN_H);
    screen_width  = VEC_FORCE_SCREEN_W;
    screen_height = VEC_FORCE_SCREEN_H;
  }

  debugPrintf("[gfx] boot mode=%s render=%dx%d (effective)\n",
              _mode == AppletOperationMode_Console ? "DOCKED" : "HANDHELD",
              screen_width, screen_height);

  SDL_SetMainReady();
  if (SDL_Init(SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) < 0)
    debugPrintf("SDL_Init failed: %s\n", SDL_GetError());

#if VEC_ASSET_PACK
  /* Mount the optional pack before the first asset open. A missing or invalid
   * pair is not an error: the loose assets tree remains the fallback. */
  if (asset_pack_open_existing(GAME_HOME)) {
    debugPrintf("[pack] mounted: %u entries, %u MB payload\n",
                (unsigned)asset_pack_entry_count(),
                (unsigned)(asset_pack_data_size() >> 20));
  } else {
    debugPrintf("[pack] not mounted: %s (using loose assets)\n", asset_pack_error());
  }
#endif

  check_data();

  /* Sweep Unity's case-sensitivity probe files, plus the hidden scratch the
   * probe is redirected to. Prevents junk accumulating on the SD card. */
  {
    DIR *dd = opendir(DATA_ROOT);
    int swept = 0;
    if (dd) {
      struct dirent *de;
      while ((de = readdir(dd))) {
        if (strncasecmp(de->d_name, "CASESENSITIVETEST", 17) == 0 ||
            strcmp(de->d_name, ".casetest") == 0) {
          char pth[320]; snprintf(pth, sizeof pth, DATA_ROOT "/%s", de->d_name);
          if (unlink(pth) == 0) swept++;
        }
      }
      closedir(dd);
    }
    if (swept) debugPrintf("[boot] swept %d case-sensitivity probe file(s)\n", swept);
  }

  debugPrintf("[boot] ===== vector_nx %s build %s %s =====\n", VECTOR_VERSION, __DATE__, __TIME__);

  /* Unity's dynamic-font fallback discovers Android font paths; nx_fonts
   * synthesizes them from the console's shared fonts. Must run before load. */
  nx_fonts_init(GAME_HOME);

  debugPrintf("[boot] loading modules...\n");
  if (load_module(&main_mod,   LIB_MAIN)   < 0) fatal_error("Could not load %s", LIB_MAIN);
  if (load_module(&unity_mod,  LIB_UNITY)  < 0) fatal_error("Could not load %s", LIB_UNITY);
  if (load_module(&il2cpp_mod, LIB_IL2CPP) < 0) fatal_error("Could not load %s", LIB_IL2CPP);
  g_il2cpp_base = (uintptr_t)il2cpp_mod.load_virtbase;
  g_il2cpp_size = il2cpp_mod.load_size;
  debugPrintf("[boot] libmain=%p libunity=%p libil2cpp=%p\n",
              main_mod.load_virtbase, unity_mod.load_virtbase, il2cpp_mod.load_virtbase);

  so_finalize(&main_mod);   so_flush_caches(&main_mod);
  so_finalize(&unity_mod);  so_flush_caches(&unity_mod);
  so_finalize(&il2cpp_mod); so_flush_caches(&il2cpp_mod);
  debugPrintf("[boot] modules finalized + flushed\n");

  /* Vector-specific IL2CPP patches (license gate now; audio/input later). */
  void *il2cpp_string_new = (void *)so_try_find_addr_rx(&il2cpp_mod,
                                                         "il2cpp_string_new");
  debugPrintf("[boot] il2cpp_string_new=%p\\n", il2cpp_string_new);
  vector_install_patches((uintptr_t)unity_mod.load_virtbase,
                         (uintptr_t)il2cpp_mod.load_virtbase,
                         il2cpp_string_new);

  /* Main thread runs init_array + the engine lifecycle; give it a stable bionic TLS. */
  static uint8_t main_tls[BIONIC_TLS_SIZE] __attribute__((aligned(16)));
  install_bionic_tls(main_tls);

  debugPrintf("[boot] running init arrays...\n");
  so_execute_init_array(&main_mod);
  so_execute_init_array(&unity_mod);
  so_execute_init_array(&il2cpp_mod);
  so_free_temp(&main_mod); so_free_temp(&unity_mod); so_free_temp(&il2cpp_mod);
  debugPrintf("[boot] init arrays done\n");

  jni_init();
  unity_environment_init(DATA_ROOT);
  android_native_update_mode();
  android_native_input_init();
  debugPrintf("[boot] jni + env + hid ready\n");

  install_bionic_tls(main_tls);

  extern void *fake_env, *fake_unityplayer_thiz, *fake_context_obj, *fake_surface_obj;
  extern void *fake_vm;

  /* Call libunity's real JNI_OnLoad(fake_vm) FIRST (exported symbol): it runs
   * jni::Initialize() (caches the JavaVM) AND registers the UnityPlayer natives,
   * which our fake RegisterNatives captures for by-name resolution below. */
  {
    fn_jnionload Unity_JNI_OnLoad =
      (fn_jnionload)so_try_find_addr_rx(&unity_mod, "JNI_OnLoad");
    if (!Unity_JNI_OnLoad) fatal_error("libunity JNI_OnLoad not found");
    debugPrintf("[boot] calling libunity JNI_OnLoad(fake_vm)...\n");
    int jver = Unity_JNI_OnLoad(fake_vm, NULL);
    debugPrintf("[boot] JNI_OnLoad returned 0x%x\n", jver);
  }

  /* Register the JavaVM with the il2cpp runtime WITHOUT calling its
   * JNI_OnLoad: the entry logs through __android_log_print first, whose GOT
   * slot is unsafe in this loader. Replicate the two stores the function makes
   * (see vector_entrypoints.h). */
  {
    uintptr_t b = (uintptr_t)il2cpp_mod.load_virtbase;
    *(void **)(b + VEC_IL2CPP_VM_GLOBAL)    = fake_vm;
    *(void **)(b + VEC_IL2CPP_HANDLER_SLOT) = (void *)(b + VEC_IL2CPP_HANDLER_FN);
    debugPrintf("[boot] il2cpp VM global set (vm=%p, handler=%p); JNI_OnLoad skipped\n",
                fake_vm, (void *)(b + VEC_IL2CPP_HANDLER_FN));
  }

  /* Resolve the UnityPlayer natives BY NAME from the captured RegisterNatives table. */
  #define RESOLVE_NATIVE(var, cast, name) do {                         \
      var = (cast)jni_lookup_unity_native(name);                       \
      if (!(var)) fatal_error("UnityPlayer native not captured: %s", name); \
    } while (0)
  RESOLVE_NATIVE(Unity_initJni,                  fn_initJni,  VEC_NATIVE_initJni);
  RESOLVE_NATIVE(Unity_nativeRecreateGfxState,   fn_gfxstate, VEC_NATIVE_nativeRecreateGfxState);
  RESOLVE_NATIVE(Unity_nativeSendSurfaceChanged, fn_v,        VEC_NATIVE_nativeSendSurfaceChanged);
  RESOLVE_NATIVE(Unity_nativeRender,             fn_z,        VEC_NATIVE_nativeRender);
  RESOLVE_NATIVE(Unity_nativeResume,             fn_v,        VEC_NATIVE_nativeResume);
  RESOLVE_NATIVE(Unity_nativeFocusChanged,       fn_vz,       VEC_NATIVE_nativeFocusChanged);
  RESOLVE_NATIVE(Unity_nativeDone,               fn_z,        VEC_NATIVE_nativeDone);
  RESOLVE_NATIVE(Unity_nativeApplicationUnload,  fn_v,        VEC_NATIVE_nativeApplicationUnload);
  Unity_nativeInjectEvent = (fn_inject)jni_lookup_unity_native(VEC_NATIVE_nativeInjectEvent);
  #undef RESOLVE_NATIVE
  debugPrintf("[boot] natives resolved (initJni=%p render=%p inject=%p)\n",
              (void *)Unity_initJni, (void *)Unity_nativeRender,
              (void *)Unity_nativeInjectEvent);

  install_bionic_tls(main_tls);

  /* Vector's initJni is 3-ARG (env,thiz,Context), same form as Unity 2020.3/2022.3. */
  debugPrintf("[boot] initJni(ctx)...\n");
  Unity_initJni(fake_env, fake_unityplayer_thiz, fake_context_obj);
  debugPrintf("[boot] nativeRecreateGfxState...\n");
  Unity_nativeRecreateGfxState(fake_env, fake_unityplayer_thiz, 0, fake_surface_obj);
  Unity_nativeSendSurfaceChanged(fake_env, fake_unityplayer_thiz);
  debugPrintf("[boot] surface changed; resume + focus\n");

  Unity_nativeResume(fake_env, fake_unityplayer_thiz);
  Unity_nativeFocusChanged(fake_env, fake_unityplayer_thiz, 1 /* hasFocus */);
  debugPrintf("[boot] resumed + focus=true\n");

  appletHook(&g_applet_cookie, nx_applet_hook, NULL);

  /* Disable the Boehm GC before the first nativeRender. First-frame managed
   * allocations can trigger a stop-the-world whose POSIX signals Switch never
   * delivers -> nativeRender would never return. */
  {
    typedef void (*fn_set_mode)(int);
    typedef void (*fn_void)(void);
    fn_set_mode il2cpp_gc_set_mode = (fn_set_mode)so_try_find_addr_rx(&il2cpp_mod, "il2cpp_gc_set_mode");
    fn_void     il2cpp_gc_disable  = (fn_void)    so_try_find_addr_rx(&il2cpp_mod, "il2cpp_gc_disable");
    if (il2cpp_gc_set_mode) { il2cpp_gc_set_mode(1); debugPrintf("[boot] il2cpp_gc_set_mode(DISABLED)\n"); }
    else debugPrintf("[boot] WARNING: il2cpp_gc_set_mode not found\n");
    if (il2cpp_gc_disable)  { il2cpp_gc_disable();   debugPrintf("[boot] il2cpp_gc_disable() -> GC OFF\n"); }
    else debugPrintf("[boot] WARNING: il2cpp_gc_disable not found\n");
  }

  diag_thread_register(NULL, 0);
  diag_set_name(NULL, "NX_UIMain");
  diag_watchdog_start();
  perf_init();
  debugPrintf("[boot] GC off; entering render loop\n");

  /* The engine's native UnityChoreographer thread never starts on this port
   * (its constructor start event is not signalled), but the frame limiter at
   * libunity+0x5E1588 waits for the counter it is supposed to advance.
   * nx_choreo_tick() drives the same tick from the main loop. */

  int frame = 0;
  while (appletMainLoop() && !jni_quit_requested) {
    /* Harness begin: this is the frame-to-frame interval clock. It only stores
     * two tick values when perf=1; when perf=0 it is one branch. */
    perf_frame_begin(frame);
    diag_frame(frame);
    g_frame_count++;
    android_native_update_mode();
    android_native_feed_hid(Unity_nativeInjectEvent, fake_env, fake_unityplayer_thiz);
    perf_hotkey(android_native_buttons());

    /* Legacy debug-only timing. It measures nativeRender() wall time, which is
     * NOT the frame interval; the perf harness records both separately. Keep
     * it fully gated so log=0 costs no clock reads on the hot path. */
    extern int g_debug_log;
    uint64_t _dbg_t0 = 0;
    unsigned _o0 = 0, _c0 = 0, _m0 = 0, _g0 = 0;
    uint64_t _rt0 = 0, _rb0 = 0, _ot0 = 0;
    if (g_debug_log) {
      _dbg_t0 = armGetSystemTick();
      _o0 = nx_stat_open; _c0 = nx_stat_commit; _m0 = nx_stat_mmap; _g0 = nx_stat_gcstop;
      _rt0 = nx_stat_read_ticks; _rb0 = nx_stat_read_bytes; _ot0 = nx_stat_open_ticks;
    }

    nx_choreo_tick();

    perf_render_begin();
    uint8_t _rendered = Unity_nativeRender(fake_env, fake_unityplayer_thiz);
    perf_frame_end(frame);
    if (!_rendered) break;
    if (frame >= 3 && (frame % 15) == 0) vec_probe_game_mode();

    if (g_debug_log) {
      const uint64_t _ns = armTicksToNs(armGetSystemTick() - _dbg_t0);
      const long _ms = (long)(_ns / 1000000ull);
      static uint64_t perf_sum_ns;
      static int perf_n, perf_over16;
      static long perf_max;
      perf_sum_ns += _ns; perf_n++;
      if (_ms > perf_max) perf_max = _ms;
      if (_ms > 17) perf_over16++;
      if (_ms >= 20) {
        const unsigned long long _rdms = (unsigned long long)((nx_stat_read_ticks - _rt0) / 19200);
        const unsigned long long _rdkb = (unsigned long long)((nx_stat_read_bytes - _rb0) / 1024);
        const unsigned long long _oms  = (unsigned long long)((nx_stat_open_ticks - _ot0) / 19200);
        debugPrintf("[perf] frame %d took %ldms  open=%u openms=%llu sd=%u mmap=%u gc=%u  read=%llums/%lluKB  touch=%d\n",
                    frame, _ms,
                    nx_stat_open - _o0, _oms, nx_stat_commit - _c0,
                    nx_stat_mmap - _m0, nx_stat_gcstop - _g0,
                    _rdms, _rdkb, nx_hook_touch_count());
        if (_ms >= 50) nx_slow_open_dump();
      }
      if (perf_n >= 300) {
        const double avg = (double)perf_sum_ns / (double)perf_n / 1000000.0;
        debugPrintf("[fps] %d frames: avg %.1fms (%.1f fps), max %ldms, >16ms %d\n",
                    perf_n, avg, avg > 0.0 ? 1000.0 / avg : 0.0, perf_max, perf_over16);
        perf_sum_ns = 0; perf_n = 0; perf_max = 0; perf_over16 = 0;
      }
    }
    /* Frame 2 is the earliest point the managed runtime is fully live; a
     * quality change or scene load can reapply Unity's 30 fps mobile default,
     * so re-assert it periodically. */
    if (frame == 2 || (frame % 60) == 0) vec_force_graphics_settings();
    if (frame == 2) {
      extern int g_debug_log;
      debugPrintf("[boot] boot complete; log=%d from here\n", config.log);
      g_debug_log = config.log;
    }
    if (frame < 5 || (frame % 120) == 0) debugPrintf("[boot] frame %d rendered\n", frame);
    frame++;
    if (frame == 1800) {
      /* Keep FastLoad for the whole session: the port is CPU/I-O bound and the
       * frame-rate target benefits more than the small thermal cost hurts. */
      debugPrintf("[boot] CPU boost stays on (performance mode)\n");
    }
    if ((frame % 120) == 0) nx_sd_flush_async();   /* ~2s durability, no frame stall */

    /* Presentation is paced by nwindowSetSwapInterval(1) + eglSwapInterval(1)
     * (android_native_unity.c / unity_imports.c). Do NOT add a second sleep
     * loop here: two independent 60 Hz clocks beat against each other, which
     * shows up as a periodic held/repeated frame even when the average is
     * exactly 60 fps. That was the old limiter. */
  }

  Unity_nativeApplicationUnload(fake_env, fake_unityplayer_thiz);
  Unity_nativeDone(fake_env, fake_unityplayer_thiz);

  perf_shutdown();   /* final RAM-ring flush on the worker, then join */
  opensles_shutdown();
  SDL_Quit();
  socketExit();

  /* Final durability pass: focus/exit are the two points where waiting for
   * fsdevCommitDevice is worth it. Then stop the worker. */
  nx_sd_flush();
  nx_sd_async_shutdown();

  extern void NX_NORETURN __libnx_exit(int rc);
  __libnx_exit(0);
  return 0;
}
