// SPDX-License-Identifier: GPL-2.0-only
// Probe the LP64 camera_module_t in the FydeOS libcamera Android HAL.
// Only metadata is requested. No streams or app sessions are opened.
#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct camera_info {
    int facing, orientation;
    uint32_t device_version;
    const void *metadata;
    int resource_cost;
    char **conflicts;
    size_t conflict_count;
};

struct module {
    uint32_t tag;
    uint16_t version, hal_version;
    const char *id, *name, *author;
    void *methods, *dso;
    uint64_t reserved[25];
    int (*count)(void);
    int (*info)(int, struct camera_info *);
    void (*callbacks)(void), (*tags)(void), (*open_legacy)(void), (*torch)(void);
    int (*init)(void);
    void *unused[5];
};
_Static_assert(offsetof(struct module, count) == 248, "LP64 hw_module_t");
_Static_assert(offsetof(struct module, init) == 296, "camera_module_t::init");
_Static_assert(sizeof(struct module) == 344, "camera module v2.5");

int main(int argc, char **argv)
{
    alarm(18);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 2) return 2;
    void *lib = dlopen(argc == 2 ? argv[1] : "/usr/lib64/camera_hal/libcamera-hal.so",
                       RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "HAL load: %s\n", dlerror());
        return 1;
    }
    struct module *module = dlsym(lib, "HMI");
    if (!module || !module->id || strcmp(module->id, "camera") ||
        module->version < 0x204 || module->version > 0x205 ||
        !module->init || !module->count || !module->info)
        return 2;
    printf("Camera HAL version=%04x\n", module->version);
    int ret = module->init();
    printf("Camera HAL init=%d\n", ret);
    if (ret) return 3;
    int count = module->count();
    printf("Camera HAL count=%d\n", count);
    if (count <= 0 || count > 2) return 4;
    for (int i = 0; i < count; i++) {
        struct camera_info info = {0};
        ret = module->info(i, &info);
        printf("Camera HAL id=%d result=%d facing=%d rotation=%d version=%04x metadata=%d\n",
               i, ret, info.facing, info.orientation, info.device_version, !!info.metadata);
        if (ret || !info.metadata) return 5;
    }
    return 0;
}
