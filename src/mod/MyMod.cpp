#include <cstdint>
#include <initializer_list>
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
constexpr const char* kCritEmitter = "minecraft:critical_hit_emitter";

struct Vec3 {
    float x;
    float y;
    float z;
};

struct HashedStringLite {
    uint64_t hash;
    std::string str;
    mutable const void* lastMatch = nullptr;
};

using AttackFn = bool (*)(void* player, void* target, int cause);
using AddParticleFn = void* (*)(void* level, int type, const Vec3& pos, const Vec3& dir, int data, const void* molang, bool isGlobal);
using SpawnParticleEffectFn = void (*)(void* level, const std::string& effectName, const Vec3& pos, void* molangVars);
using GetPosFn = const Vec3& (*)(void* actor);
using GetLevelFn = void* (*)(void* actor);

std::atomic<bool> gEnabled{false};
AttackFn gOrigAttack = nullptr;
AddParticleFn gAddParticle = nullptr;
SpawnParticleEffectFn gSpawnEffect = nullptr;
GetPosFn gGetPos = nullptr;
GetLevelFn gGetLevel = nullptr;

uintptr_t findMcBase() {
    uintptr_t base = 0;
    dl_iterate_phdr([](struct dl_phdr_info* info, size_t, void* data) -> int {
        if (info->dlpi_name && std::string(info->dlpi_name).find("libminecraftpe.so") != std::string::npos) {
            *reinterpret_cast<uintptr_t*>(data) = static_cast<uintptr_t>(info->dlpi_addr);
            return 1;
        }
        return 0;
    }, &base);
    return base;
}

void* resolveFirst(void* handle, std::initializer_list<const char*> names) {
    if (!handle) return nullptr;
    for (const char* sym : names) {
        if (void* p = dlsym(handle, sym)) return p;
    }
    return nullptr;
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
        static bool hooked = false;
        uintptr_t base = findMcBase();
        void* mc = dlopen("libminecraftpe.so", RTLD_NOLOAD);
        if (!mc) mc = RTLD_DEFAULT;

        void* attackSym = resolveFirst(mc, {
            "_ZN6Player6attackER5ActorRK16ActorDamageCause",
            "_ZN6Player6attackER5Actor",
        });
        gSpawnEffect = reinterpret_cast<SpawnParticleEffectFn>(resolveFirst(mc, {
            "_ZN5Level19spawnParticleEffectERKNSt6__ndk112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEERK4Vec3P9Dimension",
            "_ZN5Level19spawnParticleEffectERKNSt6__ndk112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEERK4Vec3P19MolangVariableMap",
        }));
        gAddParticle = reinterpret_cast<AddParticleFn>(resolveFirst(mc, {
            "_ZN5Level11addParticleE12ParticleTypeRK4Vec3S3_iPK11CompoundTagb",
        }));
        gGetPos = reinterpret_cast<GetPosFn>(resolveFirst(mc, {
            "_ZNK5Actor11getPositionEv",
        }));
        gGetLevel = reinterpret_cast<GetLevelFn>(resolveFirst(mc, {
            "_ZN5Actor8getLevelEv",
            "_ZNK5Actor8getLevelEv",
        }));

        if (!hooked && attackSym) {
            pl::memory::hook(
                attackSym,
                reinterpret_cast<void*>(&HookedPlayerAttack),
                reinterpret_cast<void**>(&gOrigAttack)
            );
            hooked = true;
        }

        std::ofstream log(kLogPath, std::ios::trunc);
        log << "enabled=1\n";
        log << "mcBase=0x" << std::hex << base << std::dec << "\n";
        log << "attack=" << (attackSym ? 1 : 0) << "\n";
        log << "spawnEffect=" << (gSpawnEffect ? 1 : 0) << "\n";
        log << "addParticle=" << (gAddParticle ? 1 : 0) << "\n";
        log << "getPos=" << (gGetPos ? 1 : 0) << "\n";
        log << "getLevel=" << (gGetLevel ? 1 : 0) << "\n";
        return true;
    }

    bool disable() {
        gEnabled.store(false, std::memory_order_relaxed);
        std::ofstream log(kLogPath, std::ios::app);
        log << "enabled=0\n";
        return true;
    }

    bool unload() {
        gEnabled.store(false, std::memory_order_relaxed);
        return true;
    }

private:
    ll::mod::NativeMod& mSelf;
};

PL_REGISTER_MOD(EveryHitCritParticlesMod, EveryHitCritParticlesMod::instance())
