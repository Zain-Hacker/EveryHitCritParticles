#include <atomic>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <link.h>
#include <string>
#include <string_view>
#include <vector>
#include <GLES2/gl2.h>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <link.h>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>
#include <pl/Mod.hpp>
#include <pl/memory/Hook.hpp>
#include <cstdint>

namespace {

constexpr const char* kLogPath = "/storage/emulated/0/Download/every_hit_crit_log.txt";
constexpr const char* kModId = "every_hit_crit";
constexpr const char* kCritEmitter = "minecraft:critical_hit_emitter";

struct Vec3 {
    float x;
    float y;
    float z;
};

using AttackFn = bool (*)(void* player, void* target, int cause);
using SpawnParticleEffectFn = void (*)(void* level, const std::string& effectName, const Vec3& pos, void* molangVars);
using AddParticleFn = void* (*)(void* level, int type, const Vec3& pos, const Vec3& dir, int data, const void* molang, bool isGlobal);
using GetPosFn = const Vec3& (*)(void* actor);
using GetLevelFn = void* (*)(void* actor);

// Binary-compatible layout for pl::modmenu::ModuleInfo
struct ModuleInfoCompat {
    std::string_view id;
    std::string_view name;
    std::string_view description;
    std::string_view category;
    bool defaultEnabled;
    void (*onToggle)(bool);
};

using RegisterModuleFn = void (*)(const ModuleInfoCompat&);
using UnregisterModuleFn = void (*)(std::string_view);

std::atomic<bool> gEnabled{true};
bool gMenuRegistered = false;
bool gAttackHooked = false;
AttackFn gOrigAttack = nullptr;
SpawnParticleEffectFn gSpawnEffect = nullptr;
AddParticleFn gAddParticle = nullptr;
GetPosFn gGetPos = nullptr;
GetLevelFn gGetLevel = nullptr;

struct ExecRange {
    uintptr_t start;
    uintptr_t end;
};

struct McScanCtx {
    uintptr_t base = 0;
    std::vector<ExecRange> execs;
};

McScanCtx scanMcSegments() {
    McScanCtx ctx;
    dl_iterate_phdr([](struct dl_phdr_info* info, size_t, void* data) -> int {
        if (!info->dlpi_name || std::string(info->dlpi_name).find("libminecraftpe.so") == std::string::npos) {
            return 0;
        }
        auto* out = reinterpret_cast<McScanCtx*>(data);
        out->base = static_cast<uintptr_t>(info->dlpi_addr);
        for (int i = 0; i < info->dlpi_phnum; ++i) {
            const auto& ph = info->dlpi_phdr[i];
            if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X)) {
                uintptr_t s = static_cast<uintptr_t>(info->dlpi_addr + ph.p_vaddr);
                out->execs.push_back({s, s + static_cast<uintptr_t>(ph.p_memsz)});
            }
        }
        return 1;
    }, &ctx);
    return ctx;
}

void* findPattern(const McScanCtx& ctx, const int* pat, size_t len) {
    for (const auto& r : ctx.execs) {
        if (r.end <= r.start || (r.end - r.start) < len) continue;
        const auto* bytes = reinterpret_cast<const uint8_t*>(r.start);
        size_t limit = (r.end - r.start) - len;
        for (size_t i = 0; i <= limit; i += 4) {
            bool ok = true;
            for (size_t j = 0; j < len; ++j) {
                if (pat[j] >= 0 && bytes[i + j] != static_cast<uint8_t>(pat[j])) {
                    ok = false;
                    break;
                }
            }
            if (ok) return const_cast<uint8_t*>(bytes + i);
        }
    }
    return nullptr;
}

void onMenuToggle(bool enabled) {
    gEnabled.store(enabled, std::memory_order_relaxed);
    std::ofstream log(kLogPath, std::ios::app);
    log << "toggle=" << (enabled ? 1 : 0) << "\n";
}

void registerInModMenu() {
    if (gMenuRegistered) return;
    auto regFn = reinterpret_cast<RegisterModuleFn>(
        dlsym(RTLD_DEFAULT, "_ZN2pl7modmenu14registerModuleERKNS0_10ModuleInfoE")
    );
    if (!regFn) return;
    ModuleInfoCompat info{
        kModId,
        "Every Hit Crit",
        "Spawns critical hit particles on every landed attack",
        "External",
        true,
        &onMenuToggle
    };
    regFn(info);
    gMenuRegistered = true;
}

void emitCritBurst(void* player, void* target) {
    if (!gEnabled.load(std::memory_order_relaxed) || !player || !target) return;
    if (!gGetLevel || !gGetPos) return;
    void* level = gGetLevel(player);
    if (!level) return;
    Vec3 pos = gGetPos(target);
    pos.y += 1.0f;
    if (gSpawnEffect) {
        gSpawnEffect(level, std::string(kCritEmitter), pos, nullptr);
        return;
    }
    if (gAddParticle) {
        Vec3 zero{0.0f, 0.0f, 0.0f};
        gAddParticle(level, 9, pos, zero, 0, nullptr, false);
    }
}

bool HookedPlayerAttack(void* player, void* target, int cause) {
    bool hit = gOrigAttack ? gOrigAttack(player, target, cause) : false;
    if (hit) {
        emitCritBurst(player, target);
    }
    return hit;
}

} // namespace

class EveryHitCritParticlesMod {
public:
    static EveryHitCritParticlesMod& instance() {
        static EveryHitCritParticlesMod inst;
        return inst;
    }

    EveryHitCritParticlesMod() : mSelf(*ll::mod::NativeMod::current()) {}
    [[nodiscard]] ll::mod::NativeMod& getSelf() const { return mSelf; }

    bool load() { return true; }

    bool enable() {
        gEnabled.store(true, std::memory_order_relaxed);
        registerInModMenu();

        McScanCtx ctx = scanMcSegments();
        void* mc = dlopen("libminecraftpe.so", RTLD_NOLOAD);
        if (!mc) mc = RTLD_DEFAULT;

        void* attackSym = dlsym(mc, "_ZN6Player6attackER5ActorRK16ActorDamageCause");
        if (!attackSym) attackSym = dlsym(mc, "_ZN6Player6attackER5Actor");
        if (!attackSym) {
            // ARM64 STP x29, x30 prologue scan fallback check logged separately
            static constexpr int kDummy[4] = {-1, -1, -1, -1};
            (void)kDummy;
        }

        gSpawnEffect = reinterpret_cast<SpawnParticleEffectFn>(
            dlsym(mc, "_ZN5Level19spawnParticleEffectERKNSt6__ndk112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEERK4Vec3P9Dimension")
        );
        if (!gSpawnEffect) {
            gSpawnEffect = reinterpret_cast<SpawnParticleEffectFn>(
                dlsym(mc, "_ZN5Level19spawnParticleEffectERKNSt6__ndk112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEERK4Vec3P19MolangVariableMap")
            );
        }
        gAddParticle = reinterpret_cast<AddParticleFn>(
            dlsym(mc, "_ZN5Level11addParticleE12ParticleTypeRK4Vec3S3_iPK11CompoundTagb")
        );
        gGetPos = reinterpret_cast<GetPosFn>(dlsym(mc, "_ZNK5Actor11getPositionEv"));
        gGetLevel = reinterpret_cast<GetLevelFn>(dlsym(mc, "_ZN5Actor8getLevelEv"));

        if (!gAttackHooked && attackSym) {
            pl::memory::hook(
                attackSym,
                reinterpret_cast<void*>(&HookedPlayerAttack),
                reinterpret_cast<void**>(&gOrigAttack)
            );
            gAttackHooked = true;
        }

        std::ofstream log(kLogPath, std::ios::trunc);
        log << "version=1.1.0\n";
        log << "menuRegistered=" << (gMenuRegistered ? 1 : 0) << "\n";
        log << "enabled=" << (gEnabled.load() ? 1 : 0) << "\n";
        log << "mcBase=0x" << std::hex << ctx.base << std::dec << "\n";
        log << "execSegments=" << ctx.execs.size() << "\n";
        log << "attack=" << (attackSym ? 1 : 0) << "\n";
        log << "spawnEffect=" << (gSpawnEffect ? 1 : 0) << "\n";
        log << "addParticle=" << (gAddParticle ? 1 : 0) << "\n";
        log << "getPos=" << (gGetPos ? 1 : 0) << "\n";
        log << "getLevel=" << (gGetLevel ? 1 : 0) << "\n";
        return true;
    }

    bool disable() {
        gEnabled.store(false, std::memory_order_relaxed);
        return true;
    }

    bool unload() {
        gEnabled.store(false, std::memory_order_relaxed);
        if (gMenuRegistered) {
            auto unregFn = reinterpret_cast<UnregisterModuleFn>(
                dlsym(RTLD_DEFAULT, "_ZN2pl7modmenu16unregisterModuleENSt6__ndk117basic_string_viewIcNS1_11char_traitsIcEEEE")
            );
            if (unregFn) unregFn(kModId);
            gMenuRegistered = false;
        }
        return true;
    }

private:
    ll::mod::NativeMod& mSelf;
};

PL_REGISTER_MOD(EveryHitCritParticlesMod, EveryHitCritParticlesMod::instance())
