#include "TITLES/T7/includes.hpp"

// The game hashes every script string into one table of 65535 slots with 16-bit links, so the table itself can't grow.
// A stock zombies map can fill 62000 of them on console. The strings that no longer fit are kept in a second table here;
// their text lives in the same pool as the others, so an id works the same everywhere in the game.

static constexpr uint32_t ROOM = 32768;
static constexpr uint32_t BUCKETS = 16384;
static constexpr uint32_t HASHED_LENGTH_MAX = 0xFF;
static constexpr size_t ENTRY_UNIT = 28;
static constexpr size_t ENTRY_OWNERS = 2;
static constexpr size_t ENTRY_LENGTH = 3;
static constexpr size_t ENTRY_TEXT = 4;
static constexpr uint8_t OWNER_ZONES = 4;
static constexpr uint8_t OWNER_ZONES_OLD = 8;
static constexpr uint32_t SECTION = 0x2C;
static constexpr intptr_t THREAD_SECTION_DEPTH = -0x240 + 4 * (intptr_t)SECTION;
static constexpr intptr_t THREAD_SECTION_LAST = -0x258;

using find_string_t = uint32_t (*)(const char*, uint32_t);
using get_string_t = uint32_t (*)(const char*, uint32_t, uint32_t);
using release_owner_t = void (*)(uint32_t);
using pool_alloc_t = uint32_t (*)(int32_t);
using pool_free_t = void (*)(uint32_t, int32_t);

struct node_t
{
    uint32_t id;
    uint32_t length;
    uint32_t next;
};

struct section_t
{
    uint32_t   section;
    uint8_t    entered;
    uint8_t    left;
    uint16_t   unused;
    section_t* previous;
};

static find_string_t SL_FindStringOfSize_s = nullptr;
static get_string_t SL_GetStringOfSize_s = nullptr;
static release_owner_t SL_ReleaseOwner_s = nullptr;
static release_owner_t DB_AgeZoneStrings_s = nullptr;
static void* Scr_ReportVariables_s = nullptr;

static node_t* g_nodes = nullptr;
static uint32_t* g_buckets = nullptr;
static uint32_t g_free = 0;
static volatile uint32_t g_count = 0;
static bool g_told = false;

static uintptr_t thread_block()
{
    uintptr_t block;

    __asm__ volatile("movq %%fs:0, %0" : "=r"(block));

    return block;
}

// The game's own lock for strings, entered the way the game does it: an error raised inside unwinds it too.
static void enter(section_t& scope)
{
    const uintptr_t thread = thread_block();
    uint32_t* const depth = (uint32_t*)(thread + THREAD_SECTION_DEPTH);

    if ((*depth)++ == 0)
        spin_lock((volatile int*)game_offset(t7_addr::maps::scriptStringLock));

    scope.section = SECTION;
    scope.entered = 1;
    scope.left = 0;
    scope.unused = 0;
    scope.previous = *(section_t**)(thread + THREAD_SECTION_LAST);
    *(section_t**)(thread + THREAD_SECTION_LAST) = &scope;
}

static void leave(section_t& scope)
{
    const uintptr_t thread = thread_block();

    *(section_t**)(thread + THREAD_SECTION_LAST) = scope.previous;

    if (--*(uint32_t*)(thread + THREAD_SECTION_DEPTH) == 0)
        spin_unlock((volatile int*)game_offset(t7_addr::maps::scriptStringLock));
}

static uint8_t* entry_of(uint32_t id)
{
    return (uint8_t*)(*(const uintptr_t*)game_offset(t7_addr::console::scrStringBase) + ENTRY_UNIT * id);
}

static uint32_t bucket_of(const char* text, uint32_t length)
{
    uint32_t hash = length;

    if (length <= HASHED_LENGTH_MAX)
        for (uint32_t i = 0; i < length; ++i)
            hash = hash * 31 + (uint8_t)text[i];

    return (hash ^ (hash >> 15)) % BUCKETS;
}

static void forget_all()
{
    memset(g_buckets, 0, BUCKETS * sizeof(*g_buckets));

    for (uint32_t i = 1; i < ROOM; ++i)
        g_nodes[i].next = i + 1 < ROOM ? i + 1 : 0;

    g_free = 1;
    g_count = 0;
}

static uint32_t find(const char* text, uint32_t length)
{
    if (!g_count)
        return 0;

    for (uint32_t at = g_buckets[bucket_of(text, length)]; at; at = g_nodes[at].next)
        if (g_nodes[at].length == length && !memcmp(entry_of(g_nodes[at].id) + ENTRY_TEXT, text, length))
            return g_nodes[at].id;

    return 0;
}

static uint32_t add(const char* text, uint32_t owners, uint32_t length)
{
    const uint32_t id = ((pool_alloc_t)game_offset(t7_addr::maps::MT_AllocIndex))((int32_t)(length + ENTRY_TEXT));

    if (!id)
        return 0;

    const uint32_t node = g_free;
    uint32_t& bucket = g_buckets[bucket_of(text, length)];
    uint8_t* const entry = entry_of(id);

    memcpy(entry + ENTRY_TEXT, text, length);
    *(uint16_t*)entry = 1;
    entry[ENTRY_OWNERS] = (uint8_t)owners;
    entry[ENTRY_LENGTH] = (uint8_t)length;

    g_free = g_nodes[node].next;
    g_nodes[node] = { id, length, bucket };
    bucket = node;
    ++g_count;

    if (!g_told)
    {
        g_told = true;
        log_info("gsc", "The game's room for script strings is full (65535), up to %u more fit now.", ROOM - 1);
    }

    return id;
}

static uint32_t SL_FindStringOfSize_d(const char* text, uint32_t length)
{
    if (g_count)
    {
        section_t scope;

        enter(scope);
        const uint32_t id = find(text, length);
        leave(scope);

        if (id)
            return id;
    }

    return SL_FindStringOfSize_s(text, length);
}

static uint32_t SL_GetStringOfSize_d(const char* text, uint32_t owners, uint32_t length)
{
    section_t scope;

    enter(scope);

    uint32_t id = find(text, length);

    if (id)
    {
        uint8_t* const entry = entry_of(id);

        if (!(entry[ENTRY_OWNERS] & owners))
        {
            __atomic_fetch_or((uint32_t*)entry, (owners & 0xFF) << 16, __ATOMIC_SEQ_CST);
            __atomic_fetch_add((uint32_t*)entry, 1, __ATOMIC_SEQ_CST);
        }
    }
    else if (g_free && !*(const uint32_t*)game_offset(t7_addr::console::scrStringHash) && !SL_FindStringOfSize_s(text, length))
    {
        id = add(text, owners, length);
    }

    if (!id)
        id = SL_GetStringOfSize_s(text, owners, length);

    leave(scope);

    return id;
}

bool t7_script_strings_free(uint32_t id, const uint8_t* entry, uint32_t length)
{
    if (!g_count)
        return false;

    section_t scope;
    bool ours = false;

    enter(scope);

    for (uint32_t* link = &g_buckets[bucket_of((const char*)entry + ENTRY_TEXT, length)]; *link; link = &g_nodes[*link].next)
    {
        const uint32_t node = *link;

        if (g_nodes[node].id != id)
            continue;

        ours = true;

        if (!*(const uint16_t*)entry)
        {
            *link = g_nodes[node].next;
            g_nodes[node].next = g_free;
            g_free = node;
            --g_count;
            ((pool_free_t)game_offset(t7_addr::maps::MT_FreeIndex))(id, (int32_t)(length + ENTRY_TEXT));
        }

        break;
    }

    leave(scope);

    return ours;
}

static void SL_ReleaseOwner_d(uint32_t owner)
{
    SL_ReleaseOwner_s(owner);

    if (!g_count)
        return;

    section_t scope;

    enter(scope);

    for (uint32_t b = 0; b < BUCKETS; ++b)
    {
        for (uint32_t at = g_buckets[b], next; at; at = next)
        {
            const node_t node = g_nodes[at];
            uint8_t* const entry = entry_of(node.id);

            next = node.next;

            if (!(entry[ENTRY_OWNERS] & owner))
                continue;

            entry[ENTRY_OWNERS] &= (uint8_t)~owner;

            if ((uint16_t)__atomic_sub_fetch((uint32_t*)entry, 1, __ATOMIC_SEQ_CST) == 0)
                t7_script_strings_free(node.id, entry, node.length);
        }
    }

    leave(scope);
}

static void DB_AgeZoneStrings_d(uint32_t a1)
{
    if (g_count)
    {
        section_t scope;

        enter(scope);

        for (uint32_t b = 0; b < BUCKETS; ++b)
        {
            for (uint32_t at = g_buckets[b]; at; at = g_nodes[at].next)
            {
                uint8_t& owners = entry_of(g_nodes[at].id)[ENTRY_OWNERS];

                if (owners & OWNER_ZONES)
                    owners = (uint8_t)((owners & ~(OWNER_ZONES | OWNER_ZONES_OLD)) | OWNER_ZONES_OLD);
            }
        }

        leave(scope);
    }

    DB_AgeZoneStrings_s(a1);
}

static uintptr_t strings_reset_mid(hook_context_t*)
{
    forget_all();

    return 0;
}

// The game prints every script variable before it reports a full table. That walk reads broken pointers and crashes,
// which hides the message that says what is full.
static uint64_t Scr_ReportVariables_d(HOOK_ARGS)
{
    log_warning("gsc", "The scripts ran out of room, the game's report of all variables is skipped.");

    return 0;
}

void t7_script_strings_install()
{
    if (!HOOK(Scr_ReportVariables, game_offset(t7_addr::maps::Scr_ReportVariables)))
        log_warning("gsc", "A full script table may crash the game instead of showing an error, a hook failed.");

    g_nodes = (node_t*)codx_calloc(ROOM, sizeof(node_t));
    g_buckets = (uint32_t*)codx_calloc(BUCKETS, sizeof(uint32_t));

    if (!g_nodes || !g_buckets)
    {
        log_warning("gsc", "Big mods may run out of script strings, there is no memory for more.");
        return;
    }

    forget_all();

    if (!hook_mid("SL_Init", game_offset(t7_addr::maps::SL_Init_table), strings_reset_mid)
        || !HOOK(SL_FindStringOfSize, game_offset(t7_addr::maps::SL_FindStringOfSize))
        || !HOOK(SL_ReleaseOwner, game_offset(t7_addr::maps::SL_ReleaseOwner))
        || !HOOK(DB_AgeZoneStrings, game_offset(t7_addr::maps::DB_AgeZoneStrings))
        || !HOOK(SL_GetStringOfSize, game_offset(t7_addr::console::SL_GetStringOfSize)))
        log_warning("gsc", "Big mods may run out of script strings, a hook failed.");
}
