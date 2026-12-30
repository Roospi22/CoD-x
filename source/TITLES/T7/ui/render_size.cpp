#include "TITLES/T7/includes.hpp"

static constexpr char RENDER_DVAR[] = "r_sceneResolutionMultiplier";
static constexpr int PERCENT_NATIVE = 100;
static constexpr int PERCENT_MAX = 200;
static constexpr int SCENE_WIDTH = 1920;
static constexpr int SCENE_HEIGHT = 1080;
static constexpr int SCENE_WIDTH_ALIGN = 8;
static constexpr int SCENE_HEIGHT_ALIGN = 2;
static constexpr int OUTPUT_4K = 2160;
static constexpr int32_t UHD_MODE_1080P = 0;
static constexpr uint64_t POOL_PRO = 0x19710000;
static constexpr uint64_t POOL_PER_SCENE = 300ull * 1024 * 1024;
// A 4K output starts with a bigger pool. Its need, measured up to 200%, is 380 MB + 251 MB per 1080p scene; the rest is margin.
static constexpr uint64_t POOL_4K_PER_SCENE = 252ull * 1024 * 1024;
static constexpr uint64_t POOL_4K_SPARE = 368ull * 1024 * 1024;
static constexpr uint64_t POOL_ALIGN = 2ull * 1024 * 1024;
static constexpr uint8_t SKIP_TEMPORAL_TARGETS[] = { 0x74, 0x29 };
static constexpr uint8_t MAKE_TEMPORAL_TARGETS[] = { 0x90, 0x90 };

static int g_percent = PERCENT_NATIVE;
static int g_limit = PERCENT_NATIVE;
static int g_most = PERCENT_NATIVE;
static uint64_t g_pool_added = 0;

static void read_saved_percent(const console_args_t& args, void* user)
{
    if (args.argc >= 2 && str_equals_nocase(args.argv[0], RENDER_DVAR))
        *(int*)user = atoi(args.argv[1]);
}

static int saved_percent()
{
    char path[256];
    int32_t user = 0;
    int percent = 0;
    const bool opened = sceUserServiceGetInitialUser(&user) < 0 && sceUserServiceInitialize(nullptr) >= 0;
    const bool found = t7_user_file(0, T7_GRAPHICS_FILE, path, sizeof(path));

    if (opened)
        sceUserServiceTerminate();

    if (found)
        console_config_each(path, read_saved_percent, &percent);
    else
        log_warning("graphics", "the saved render resolution was not read, no user is signed in yet");

    return percent;
}

static int scaled(int size, int align)
{
    return (size * g_percent + 50 * align) / (100 * align) * align;
}

int t7_render_max()
{
    return g_most;
}

int t7_render_limit()
{
    return g_limit;
}

// The output height is not known yet when this memory is set aside, so it is the need of a 1080p output, which is the larger one.
static size_t extra_bytes(int percent)
{
    const uint64_t native = (uint64_t)PERCENT_NATIVE * PERCENT_NATIVE;
    const uint64_t wanted = (uint64_t)percent * percent;

    if (percent <= PERCENT_NATIVE)
        return 0;

    return (size_t)((POOL_PER_SCENE * (wanted - native) / native + POOL_ALIGN - 1) & ~(POOL_ALIGN - 1));
}

static uint64_t extra_bytes_4k(int percent)
{
    const uint64_t native = (uint64_t)PERCENT_NATIVE * PERCENT_NATIVE;
    const uint64_t scenes = POOL_4K_PER_SCENE * ((uint64_t)percent * percent) / native;

    if (percent <= PERCENT_NATIVE || scenes <= POOL_4K_SPARE)
        return 0;

    return (scenes - POOL_4K_SPARE + POOL_ALIGN - 1) & ~(POOL_ALIGN - 1);
}

size_t t7_render_fit(size_t spare)
{
    g_most = PERCENT_NATIVE;

    if (sceKernelIsNeoMode())
        while (g_most < PERCENT_MAX && extra_bytes(g_most + 1) <= spare)
            ++g_most;

    if (g_percent > g_most)
    {
        log_warning("graphics", "There is not enough memory for %d%% render resolution, it is set to %d%%. Extra memory in nexHEN allows more", g_percent, g_most);
        g_percent = g_most;
    }

    return extra_bytes(g_percent);
}

static uintptr_t size_buffer_pool(hook_context_t* context)
{
    g_pool_added = context->r15 > POOL_PRO ? extra_bytes_4k(g_percent) : extra_bytes(g_percent);
    context->r15 += g_pool_added;
    return 0;
}

// At a 4K output the game draws in checkerboard mode, which only works at its own size, and doesn't create the temporal
// targets that every other mode draws into. Leaving checkerboard without creating them freezes the GPU.
static bool leave_checkerboard(uintptr_t base)
{
    static bool made = false;
    const uintptr_t skip = base + t7_addr::drawing::R_Init_skipTemporalTargets;
    const uintptr_t mode = *(const uintptr_t*)(base + t7_addr::drawing::r_uhdMode);

    if (!mode || !readable(mode, T7_DVAR_CURRENT + sizeof(int32_t)))
        return false;

    if (!made)
        made = !memcmp((const void*)skip, SKIP_TEMPORAL_TARGETS, sizeof(SKIP_TEMPORAL_TARGETS))
            && patch_code(skip, MAKE_TEMPORAL_TARGETS, sizeof(MAKE_TEMPORAL_TARGETS));

    if (made)
        *(volatile int32_t*)(mode + T7_DVAR_CURRENT) = UHD_MODE_1080P;

    return made;
}

static uintptr_t size_scene(hook_context_t* context)
{
    if (g_percent <= PERCENT_NATIVE)
        return 0;

    const uintptr_t base = (uintptr_t)get_base_address();

    if (*(const uint16_t*)(base + t7_addr::drawing::outputHeight) == OUTPUT_4K && !leave_checkerboard(base))
    {
        log_warning("graphics", "the render resolution stays at 100%%, the game's 4K mode could not be changed");
        g_percent = PERCENT_NATIVE;
        return 0;
    }

    context->rcx = (uint32_t)scaled(SCENE_WIDTH, SCENE_WIDTH_ALIGN);
    context->rdx = (uint32_t)scaled(SCENE_HEIGHT, SCENE_HEIGHT_ALIGN);
    g_limit = g_percent;

    log_info("graphics", "Render resolution: %dx%d (%d%%), %u MB more for render buffers", (int)context->rcx, (int)context->rdx, g_percent,
        (unsigned)(g_pool_added >> 20));
    return 0;
}

void t7_render_reserve()
{
    if (!sceKernelIsNeoMode())
        return;

    const int percent = saved_percent();

    if (percent <= PERCENT_NATIVE)
        return;

    const uintptr_t base = (uintptr_t)get_base_address();

    if (!hook_mid("PMem_Init_renderTargetPool", base + t7_addr::memory::PMem_Init_renderTargetPool, size_buffer_pool))
    {
        log_warning("graphics", "the render resolution cannot go above 100%%");
        return;
    }

    g_percent = percent < PERCENT_MAX ? percent : PERCENT_MAX;

    if (!hook_mid("R_Init_displaySize", base + t7_addr::drawing::R_Init_displaySize, size_scene))
    {
        g_percent = PERCENT_NATIVE;
        log_warning("graphics", "the render resolution cannot go above 100%%");
    }
}
