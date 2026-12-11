// StorageESP 0.1 alpha - contorno de containers (bau, barril, shulker...) no mundo.
//
// Desenho: reaproveita o pipeline validado no DrawProbe (hooks U/D/R1/R2/T da 26.70,
// Tessellator + renderMeshImmediately + material do jogo). Linhas relativas a camera.
//
// Descoberta dos containers (sem funcoes do jogo): RTTI + varredura de heap.
//   1) acha o typeinfo/vtable de ChestBlockActor, BarrelBlockActor etc. na lib
//   2) varre o heap atras de objetos cujo primeiro qword e essa vtable
//   3) calibra o offset do BlockPos dentro do objeto (int x,y,z perto da camera)
//
// Config: Mod Menu do launcher (modulo "Storage ESP"), salva em kurumi/storageesp.cfg
// Logs:   kurumi/storageesp_log.txt (resumo) e kurumi/storageesp_ck.txt (checkpoints, fsync)
#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <link.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#define KDIR "/storage/emulated/0/Android/media/org.levimc.launcher/kurumi/"

namespace {

// ---- enderecos da 26.70 (VA a partir da base da libminecraftpe.so), do DrawProbe ----
constexpr std::uintptr_t kOffU = 0x7d42ecc;
constexpr std::uintptr_t kOffD = 0xad74c0c;
constexpr std::uintptr_t kOffR1 = 0xad0c18c;
constexpr std::uintptr_t kOffR2 = 0xad0bca8;
constexpr std::uintptr_t kOffT = 0xa1c7d40;
constexpr std::uintptr_t kOffTessColor = 0xa1c82f4;
constexpr std::uintptr_t kOffTessVertex = 0xa1c8590;
constexpr std::uintptr_t kOffMatGroupSig = 0x8fa7300;

constexpr std::size_t kLrpCam = 0x61c;
constexpr std::size_t kScTess = 0xB0;
constexpr std::size_t kScColorHolder = 0x30;
constexpr std::size_t kHolderDirty = 0x10;
constexpr std::size_t kMeshDataSize = 0x58;
constexpr std::size_t kGroupOffset = 32;

constexpr int kHooks = 5;
constexpr int kU = 0, kD = 1, kR1 = 2, kR2 = 3, kT = 4;
constexpr const char* kHookName[kHooks] = {"U", "D", "R1", "R2", "T"};
constexpr std::uintptr_t kHookOff[kHooks] = {kOffU, kOffD, kOffR1, kOffR2, kOffT};

// ---- tipos de container ----
constexpr int kTypeCount = 7;
const char* const kTypeName[kTypeCount] = {"Bau", "Ender chest", "Barril", "Shulker", "Funil", "Fornalha", "Dropper/Dispenser"};
const float kTypeColor[kTypeCount][3] = {{1.0f, 0.65f, 0.0f}, {0.65f, 0.25f, 1.0f}, {0.85f, 0.5f, 0.2f},
                                         {1.0f, 0.3f, 1.0f},  {0.75f, 0.75f, 0.75f}, {1.0f, 0.3f, 0.2f},
                                         {0.2f, 0.9f, 0.9f}};
const char* const kCfgKey[kTypeCount] = {"chest", "ender", "barrel", "shulker", "hopper", "furnace", "dropper"};
const char* const kCfgLabel[kTypeCount] = {"Baus", "Ender chests", "Barris", "Shulker boxes", "Funis (hopper)", "Fornalhas", "Droppers/Dispensers"};
const bool kCfgDefault[kTypeCount] = {true, true, true, true, false, false, false};

struct ClassSpec {
    const char* name;
    int type;
};
const ClassSpec kClasses[] = {
    {"ChestBlockActor", 0},      {"EnderChestBlockActor", 1}, {"BarrelBlockActor", 2},   {"ShulkerBoxBlockActor", 3},
    {"HopperBlockActor", 4},     {"FurnaceBlockActor", 5},    {"BlastFurnaceBlockActor", 5}, {"SmokerBlockActor", 5},
    {"DropperBlockActor", 6},    {"DispenserBlockActor", 6},
};
constexpr int kClassCount = static_cast<int>(sizeof(kClasses) / sizeof(kClasses[0]));

// ---- materiais candidatos (indice 3 = "custom" vindo de storageesp.cfg: material=nome) ----
constexpr int kMatCount = 4;
const char* const kMatName[3] = {"selection_box", "selection_overlay", "name_tag"};

constexpr int kMaxBoxes = 160;
constexpr int kObjBytes = 0x200;
constexpr int kVerifyDraws = 5;

using Fn = std::uint64_t (*)(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t,
                             std::uint64_t, std::uint64_t);
using BeginFn = void (*)(void*, void*, int, int, int);
using ColorFn = void (*)(void*, float, float, float, float);
using VertexFn = void (*)(void*, float, float, float);
using RenderFn = void (*)(void*, void*, void*, char*);

struct HashedString {
    std::uint64_t hash = 0;
    std::string str;
    mutable const HashedString* lastMatch = nullptr;
    explicit HashedString(const char* s) : str(s ? s : "") {
        if (str.empty()) return;
        constexpr std::uint64_t kOffset = 0xCBF29CE484222325ULL;
        constexpr std::uint64_t kPrime = 0x100000001B3ULL;
        std::uint64_t h = kOffset;
        for (char ch : str) h = static_cast<std::uint64_t>(static_cast<unsigned char>(ch)) ^ (kPrime * h);
        hash = h;
    }
};

struct MaterialPtr {
    void* data[2]{nullptr, nullptr};
    MaterialPtr() = default;
    MaterialPtr(const MaterialPtr&) = delete;
    MaterialPtr& operator=(const MaterialPtr&) = delete;
    MaterialPtr(MaterialPtr&& o) noexcept : data{o.data[0], o.data[1]} {
        o.data[0] = nullptr;
        o.data[1] = nullptr;
    }
    MaterialPtr& operator=(MaterialPtr&& o) noexcept {
        if (this != &o) {
            data[0] = o.data[0];
            data[1] = o.data[1];
            o.data[0] = nullptr;
            o.data[1] = nullptr;
        }
        return *this;
    }
    ~MaterialPtr() {}
};

struct MatSlot {
    std::uint64_t d[2];
    int source;
};

struct Box {
    float x, y, z;
    int type;
};

// ---------------------------------------------------------------- estado
void* g_orig[kHooks]{};
std::atomic<std::uint64_t> g_calls[kHooks]{};
std::atomic<int> g_renderTid{0};
thread_local bool t_inDraw = false;

std::uintptr_t g_base = 0, g_end = 0;
std::atomic_bool g_installed{false};
std::atomic_bool g_installing{false};
std::atomic_bool g_stop{false};

std::atomic<std::uint64_t> g_lrp{0};
std::uint64_t g_sc = 0, g_tess = 0;  // so a thread de render escreve
std::atomic<std::uint64_t> g_rEvt{0};
std::atomic<std::uint64_t> g_frames{0};
std::atomic<std::uint64_t> g_draws{0};
std::atomic<int> g_lastSkip{0};

MatSlot g_mats[8];
int g_matCount = 0;
MaterialPtr g_matRes[kMatCount];
bool g_matOk[kMatCount]{};
bool g_matTried[kMatCount]{};
std::atomic<int> g_matBad{0};      // mascara de materiais que crasharam
std::atomic<int> g_matDraws[kMatCount]{};
bool g_groupTried = false;
std::uintptr_t g_group = 0;
std::string g_customMat;

// configuracao (Mod Menu)
std::atomic_bool gOn{true};
std::atomic_bool gType[kTypeCount];
std::atomic_int gDist{128};
std::atomic_bool gTracers{false};
std::atomic_int gInterval{6};
std::atomic_int gMat{0};
std::atomic_bool gDebug{true};

// containers achados (publicado pela thread de scan, lido pela de render)
std::mutex g_snapMutex;
std::shared_ptr<const std::vector<Box>> g_snap;
std::atomic<std::uint64_t> g_scanFinishedFrames{0};

FILE* g_log = nullptr;
std::mutex g_logMutex;
int g_ckFd = -1;
int g_markFd = -1;
std::atomic<int> g_ckBudget{600};
std::chrono::steady_clock::time_point g_start = std::chrono::steady_clock::now();
std::atomic_bool g_scanCrashed{false};

double nowSeconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count(); }

void logf(const char* format, ...) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (!g_log) return;
    va_list args;
    va_start(args, format);
    std::vfprintf(g_log, format, args);
    va_end(args);
    std::fputc('\n', g_log);
    std::fflush(g_log);
}

void ck(const char* format, ...) {
    if (g_ckFd < 0) return;
    if (g_ckBudget.fetch_sub(1) <= 0) return;
    char buffer[400];
    va_list args;
    va_start(args, format);
    int n = std::vsnprintf(buffer, sizeof(buffer) - 2, format, args);
    va_end(args);
    if (n <= 0) return;
    if (n > static_cast<int>(sizeof(buffer)) - 2) n = static_cast<int>(sizeof(buffer)) - 2;
    buffer[n++] = '\n';
    (void)!write(g_ckFd, buffer, static_cast<size_t>(n));
    fsync(g_ckFd);
}

// Marca de "passo em andamento" (se o jogo crashar, a proxima sessao sabe qual foi).
void setMark(const char* tag) {
    if (g_markFd < 0) return;
    char buffer[32];
    std::memset(buffer, ' ', sizeof(buffer));
    const std::size_t n = std::strlen(tag) < 30 ? std::strlen(tag) : 30;
    std::memcpy(buffer, tag, n);
    buffer[31] = '\n';
    (void)!pwrite(g_markFd, buffer, sizeof(buffer), 0);
    fsync(g_markFd);
}

// ---------------------------------------------------------------- config
bool parseBool(const std::string& v, bool fallback) {
    if (v == "true" || v == "1" || v == "on") return true;
    if (v == "false" || v == "0" || v == "off") return false;
    return fallback;
}

int parseInt(const std::string& v, int fallback) {
    char* end = nullptr;
    const long x = std::strtol(v.c_str(), &end, 10);
    return end == v.c_str() ? fallback : static_cast<int>(x);
}

void saveConfig() {
    if (FILE* f = std::fopen(KDIR "storageesp.cfg", "w")) {
        for (int i = 0; i < kTypeCount; ++i) std::fprintf(f, "%s=%d\n", kCfgKey[i], gType[i].load() ? 1 : 0);
        std::fprintf(f, "dist=%d\ntracers=%d\ninterval=%d\nmaterial=%d\ndebug=%d\nbadmat=%d\nscancrash=%d\n", gDist.load(),
                     gTracers.load() ? 1 : 0, gInterval.load(), gMat.load(), gDebug.load() ? 1 : 0, g_matBad.load(),
                     g_scanCrashed.load() ? 1 : 0);
        if (!g_customMat.empty()) std::fprintf(f, "custommat=%s\n", g_customMat.c_str());
        std::fclose(f);
    }
}

void loadConfig() {
    for (int i = 0; i < kTypeCount; ++i) gType[i].store(kCfgDefault[i]);
    FILE* f = std::fopen(KDIR "storageesp.cfg", "r");
    if (!f) return;
    char line[160];
    while (std::fgets(line, sizeof(line), f)) {
        char* eq = std::strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        std::string key(line), val(eq + 1);
        while (!val.empty() && (val.back() == '\n' || val.back() == '\r')) val.pop_back();
        bool matched = false;
        for (int i = 0; i < kTypeCount; ++i) {
            if (key == kCfgKey[i]) {
                gType[i].store(parseBool(val, kCfgDefault[i]));
                matched = true;
            }
        }
        if (matched) continue;
        if (key == "dist") gDist.store(std::clamp(parseInt(val, 128), 16, 256));
        else if (key == "tracers") gTracers.store(parseBool(val, false));
        else if (key == "interval") gInterval.store(std::clamp(parseInt(val, 6), 2, 30));
        else if (key == "material") gMat.store(std::clamp(parseInt(val, 0), 0, kMatCount - 1));
        else if (key == "debug") gDebug.store(parseBool(val, true));
        else if (key == "badmat") g_matBad.store(parseInt(val, 0));
        else if (key == "scancrash") g_scanCrashed.store(parseInt(val, 0) != 0);
        else if (key == "custommat") g_customMat = val;
    }
    std::fclose(f);
}

// Apos um crash: o marcador diz o que estava rodando.
void attributeCrash() {
    g_markFd = open(KDIR "storageesp_mark.txt", O_RDWR | O_CREAT, 0644);
    if (g_markFd < 0) return;
    char buffer[32]{};
    const auto n = pread(g_markFd, buffer, sizeof(buffer) - 1, 0);
    if (n > 0) {
        if ((buffer[0] == 'M' || buffer[0] == 'D') && buffer[1] == ':' && buffer[2] >= '0' && buffer[2] < '0' + kMatCount) {
            const int idx = buffer[2] - '0';
            g_matBad.fetch_or(1 << idx);
            ck("CRASH na sessao anterior (%c) com o material %d -> material bloqueado", buffer[0], idx);
        } else if (buffer[0] == 'S') {
            g_scanCrashed.store(true);
            ck("CRASH na sessao anterior durante a varredura -> varredura desligada");
        }
    }
    saveConfig();
    setMark("-");
}

// ---------------------------------------------------------------- memoria
bool inLib(std::uint64_t p) { return g_base && p >= g_base && p < g_end; }

bool plausible(std::uint64_t pointer) {
    const std::uint64_t untagged = pointer & 0x00ffffffffffffffull;
    return untagged > 0x10000 && untagged < 0x0001000000000000ull;
}

// Leitura segura (pequena): o kernel recusa o write() se o ponteiro for invalido.
bool safeRead(std::uint64_t address, void* out, std::size_t size) {
    static int fds[2] = {-1, -1};
    static std::once_flag once;
    static std::mutex pipeMutex;
    std::call_once(once, [] {
        if (pipe(fds) == 0) {
            fcntl(fds[0], F_SETFL, O_NONBLOCK);
            fcntl(fds[1], F_SETFL, O_NONBLOCK);
        }
    });
    if (fds[0] < 0 || size == 0 || size > 4096) return false;
    std::lock_guard<std::mutex> lock(pipeMutex);
    const auto written = write(fds[1], reinterpret_cast<const void*>(address), size);
    if (written != static_cast<ssize_t>(size)) {
        char drain[4096];
        while (read(fds[0], drain, sizeof(drain)) > 0) {}
        return false;
    }
    return read(fds[0], out, size) == static_cast<ssize_t>(size);
}

bool readQword(std::uint64_t address, std::uint64_t& value) {
    if (!plausible(address)) return false;
    return safeRead(address, &value, sizeof(value));
}

// Leitura em bloco (varredura): process_vm_readv no proprio processo.
bool bulkRead(std::uintptr_t address, void* out, std::size_t size) {
    iovec local{out, size};
    iovec remote{reinterpret_cast<void*>(address), size};
    const ssize_t n = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    return n == static_cast<ssize_t>(size);
}

std::uintptr_t resolveADRP(std::uint32_t* insns, std::size_t count, std::uint32_t targetReg) {
    for (std::size_t i = 0; i < count; i++) {
        std::uint32_t insn = insns[i];
        if ((insn & 0x1F) != targetReg) continue;
        if ((insn & 0x9F000000) == 0x90000000) {
            std::uintptr_t page = (reinterpret_cast<std::uintptr_t>(&insns[i]) & ~0xFFFULL) +
                                  ((std::int64_t)((std::uint64_t)(((insn >> 3) & 0x1FFFFC) | ((insn >> 29) & 3)) << 43) >> 31);
            for (std::size_t j = i + 1; j < count; j++) {
                std::uint32_t add = insns[j];
                if ((add & 0xFF000000) == 0x91000000 && ((add >> 5) & 0x1F) == targetReg && (add & 0x1F) == targetReg) {
                    std::uint32_t imm12 = (add >> 10) & 0xFFF;
                    if (add & 0x400000) imm12 <<= 12;
                    return page + imm12;
                }
                if ((add & 0x1F) == targetReg) break;
            }
        }
    }
    return 0;
}

void captureMaterial(std::uint64_t pointer, int source) {
    if (g_matCount >= 8 || !plausible(pointer)) return;
    std::uint64_t raw[2]{};
    if (!safeRead(pointer, raw, sizeof(raw)) || !raw[0]) return;
    for (int i = 0; i < g_matCount; ++i) {
        if (g_mats[i].d[0] == raw[0]) return;
    }
    g_mats[g_matCount].d[0] = raw[0];
    g_mats[g_matCount].d[1] = raw[1];
    g_mats[g_matCount].source = source;
    ++g_matCount;
}

// ---------------------------------------------------------------- materiais
const char* matNameOf(int idx) {
    if (idx >= 0 && idx < 3) return kMatName[idx];
    return g_customMat.empty() ? nullptr : g_customMat.c_str();
}

void resolveGroup() {
    std::uint32_t words[2]{};
    if (!safeRead(g_base + kOffMatGroupSig, words, sizeof(words))) {
        ck("resolveGroup: nao leu as instrucoes");
        return;
    }
    const std::uintptr_t global = resolveADRP(reinterpret_cast<std::uint32_t*>(g_base + kOffMatGroupSig), 2, 0);
    if (!global) {
        ck("resolveGroup: ADRP nao decodificou");
        return;
    }
    g_group = global + kGroupOffset;
    std::uint64_t vtable = 0, fn = 0;
    const bool ok = readQword(g_group, vtable) && readQword(vtable + 16, fn) && inLib(vtable) && inLib(fn);
    ck("resolveGroup: grupo=lib+0x%llx validacao=%s", (unsigned long long)(g_group - g_base), ok ? "ok" : "FALHOU");
    if (!ok) g_group = 0;
}

// Resolve o material de indice idx (thread de render, 1x por indice).
void resolveMaterial(int idx) {
    if (idx < 0 || idx >= kMatCount || g_matTried[idx]) return;
    g_matTried[idx] = true;
    if (g_matBad.load() & (1 << idx)) {
        ck("material %d bloqueado (crashou antes)", idx);
        return;
    }
    const char* name = matNameOf(idx);
    if (!name) {
        ck("material %d: sem nome (defina custommat= no cfg)", idx);
        return;
    }
    if (!g_groupTried) {
        g_groupTried = true;
        resolveGroup();
    }
    if (!g_group) return;
    std::uint64_t vtable = 0, fn = 0;
    if (!readQword(g_group, vtable) || !readQword(vtable + 16, fn) || !inLib(fn)) return;
    HashedString hs(name);
    using GetMat = MaterialPtr (*)(void*, const HashedString*);
    char tag[16];
    std::snprintf(tag, sizeof(tag), "M:%d", idx);
    setMark(tag);
    g_matRes[idx] = reinterpret_cast<GetMat>(fn)(reinterpret_cast<void*>(g_group), &hs);
    setMark("-");
    g_matOk[idx] = g_matRes[idx].data[0] != nullptr;
    ck("material %d \"%s\": %s", idx, name, g_matOk[idx] ? "ok" : "nao encontrado");
}

// ---------------------------------------------------------------- desenho
void pushSeg(std::vector<float>& v, float ax, float ay, float az, float bx, float by, float bz) {
    v.push_back(ax); v.push_back(ay); v.push_back(az);
    v.push_back(bx); v.push_back(by); v.push_back(bz);
}

void drawEsp() {
    if (!gOn.load()) return;
    std::shared_ptr<const std::vector<Box>> snap;
    {
        std::lock_guard<std::mutex> lock(g_snapMutex);
        snap = g_snap;
    }
    if (!snap || snap->empty()) return;

    auto skip = [&](int reason) { g_lastSkip.store(reason); };
    const std::uint64_t lrp = g_lrp.load();
    if (!g_sc || !g_tess || !lrp) return skip(1);
    std::uint64_t tessCheck = 0;
    if (!readQword(g_sc + kScTess, tessCheck) || tessCheck != g_tess) return skip(2);
    float cam[3]{};
    if (!safeRead(lrp + kLrpCam, cam, sizeof(cam)) || !std::isfinite(cam[0]) || !std::isfinite(cam[1]) || !std::isfinite(cam[2]))
        return skip(3);

    // material: o escolhido; senao qualquer um que ja resolveu; senao o capturado
    int idx = gMat.load();
    if (idx < 0 || idx >= kMatCount) idx = 0;
    const std::uint64_t* material = nullptr;
    int usedIdx = -1;
    if (g_matOk[idx]) {
        material = reinterpret_cast<const std::uint64_t*>(g_matRes[idx].data);
        usedIdx = idx;
    } else {
        for (int i = 0; i < kMatCount && !material; ++i) {
            if (g_matOk[i] && !(g_matBad.load() & (1 << i))) {
                material = reinterpret_cast<const std::uint64_t*>(g_matRes[i].data);
                usedIdx = i;
            }
        }
        if (!material && g_matCount > 0) material = g_mats[0].d;
    }
    if (!material) return skip(4);

    std::uint64_t holder = 0;
    float saved[4]{};
    if (!readQword(g_sc + kScColorHolder, holder) || !plausible(holder) || !safeRead(holder, saved, sizeof(saved))) return skip(5);

    // monta os segmentos (cor por segmento via vetor paralelo)
    const float maxDist = static_cast<float>(gDist.load());
    const bool tracers = gTracers.load();
    std::vector<float> pts;      // 6 floats por segmento
    std::vector<int> segType;    // tipo por segmento
    pts.reserve(24 * 12 * 3);
    int boxes = 0;
    for (const Box& b : *snap) {
        if (boxes >= kMaxBoxes) break;
        if (b.type < 0 || b.type >= kTypeCount || !gType[b.type].load()) continue;
        const float cx = b.x + 0.5f, cy = b.y + 0.5f, cz = b.z + 0.5f;
        const float dx = cx - cam[0], dy = cy - cam[1], dz = cz - cam[2];
        if (dx * dx + dy * dy + dz * dz > maxDist * maxDist) continue;
        const float e = 0.004f;
        const float x0 = b.x - e, x1 = b.x + 1 + e, y0 = b.y - e, y1 = b.y + 1 + e, z0 = b.z - e, z1 = b.z + 1 + e;
        const float c[8][3] = {{x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1},
                               {x0, y1, z0}, {x1, y1, z0}, {x1, y1, z1}, {x0, y1, z1}};
        static const int edges[12][2] = {{0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6}, {6, 7}, {7, 4},
                                         {0, 4}, {1, 5}, {2, 6}, {3, 7}};
        for (const auto& ed : edges) {
            pushSeg(pts, c[ed[0]][0], c[ed[0]][1], c[ed[0]][2], c[ed[1]][0], c[ed[1]][1], c[ed[1]][2]);
            segType.push_back(b.type);
        }
        if (tracers) {
            pushSeg(pts, cam[0], cam[1] - 0.25f, cam[2], cx, cy, cz);
            segType.push_back(b.type);
        }
        ++boxes;
    }
    if (segType.empty()) return;
    const int nverts = static_cast<int>(segType.size()) * 2;

    const bool marked = usedIdx >= 0 && g_matDraws[usedIdx].load() < kVerifyDraws;
    char tag[16];
    if (marked) {
        std::snprintf(tag, sizeof(tag), "D:%d", usedIdx);
        setMark(tag);
    }

    const float white[4] = {1.f, 1.f, 1.f, 1.f};
    std::memcpy(reinterpret_cast<void*>(holder), white, sizeof(white));
    reinterpret_cast<std::uint8_t*>(holder)[kHolderDirty] = 1;

    void* tess = reinterpret_cast<void*>(g_tess);
    void* sc = reinterpret_cast<void*>(g_sc);
    const auto tessBegin = reinterpret_cast<BeginFn>(g_orig[kT]);
    const auto tessColor = reinterpret_cast<ColorFn>(g_base + kOffTessColor);
    const auto tessVertex = reinterpret_cast<VertexFn>(g_base + kOffTessVertex);
    const auto renderMesh = reinterpret_cast<RenderFn>(g_orig[kR2]);

    t_inDraw = true;
    tessBegin(tess, nullptr, 4, nverts, 0);
    int lastType = -1;
    for (std::size_t s = 0; s < segType.size(); ++s) {
        if (segType[s] != lastType) {
            lastType = segType[s];
            tessColor(tess, kTypeColor[lastType][0], kTypeColor[lastType][1], kTypeColor[lastType][2], 1.0f);
        }
        const float* p = &pts[s * 6];
        tessVertex(tess, p[0] - cam[0], p[1] - cam[1], p[2] - cam[2]);
        tessVertex(tess, p[3] - cam[0], p[4] - cam[1], p[5] - cam[2]);
    }
    char meshData[kMeshDataSize]{};
    renderMesh(sc, tess, const_cast<std::uint64_t*>(material), meshData);
    t_inDraw = false;

    std::memcpy(reinterpret_cast<void*>(holder), saved, sizeof(saved));
    reinterpret_cast<std::uint8_t*>(holder)[kHolderDirty] = 1;

    g_draws.fetch_add(1);
    if (usedIdx >= 0) {
        const int done = g_matDraws[usedIdx].fetch_add(1) + 1;
        if (marked) {
            setMark("-");
            if (done == kVerifyDraws) ck("material %d verificado (%d desenhos sem crash)", usedIdx, done);
        }
    }
}

void onFrameStart() {
    g_rEvt.store(0);
    const std::uint64_t frame = g_frames.fetch_add(1) + 1;
    if (frame >= 240) resolveMaterial(std::clamp(gMat.load(), 0, kMatCount - 1));  // 1x por indice
}

template <int I>
std::uint64_t detour(std::uint64_t a0, std::uint64_t a1, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4,
                     std::uint64_t a5, std::uint64_t a6, std::uint64_t a7) {
    const Fn orig = reinterpret_cast<Fn>(g_orig[I]);
    if (t_inDraw) return orig(a0, a1, a2, a3, a4, a5, a6, a7);
    g_calls[I].fetch_add(1, std::memory_order_relaxed);
    const int tid = static_cast<int>(syscall(SYS_gettid));
    if (I == kU) {
        int expected = 0;
        g_renderTid.compare_exchange_strong(expected, tid);
    }
    const bool onRender = tid == g_renderTid.load(std::memory_order_relaxed);
    if (onRender) {
        if (I == kD && plausible(a0)) g_lrp.store(a0);
        if (I == kR1 || I == kR2) {
            if (plausible(a0)) g_sc = a0;
            if (plausible(a1)) g_tess = a1;
            captureMaterial(a2, I);
        }
    }
    const std::uint64_t result = orig(a0, a1, a2, a3, a4, a5, a6, a7);
    if (onRender) {
        if (I == kU) {
            onFrameStart();
        } else if (I == kR1 || I == kR2) {
            const std::uint64_t evt = g_rEvt.fetch_add(1) + 1;
            if (evt == 1) drawEsp();  // so o primeiro evento R do frame (os demais caem no HUD)
        }
    }
    return result;
}

// ---------------------------------------------------------------- RTTI + varredura
struct Seg {
    std::uintptr_t begin, end;
    bool exec;
};
std::vector<Seg> g_segs;

struct ClassInfo {
    std::string mangled;
    int type = 0;
    const char* name = nullptr;
    std::uintptr_t nameAddr = 0, typeinfo = 0, vtable = 0;
};
std::vector<ClassInfo> g_classes;

bool collectSegments() {
    g_segs.clear();
    dl_iterate_phdr(
        [](dl_phdr_info* info, std::size_t, void*) -> int {
            if (!info->dlpi_name || !std::strstr(info->dlpi_name, "libminecraftpe.so")) return 0;
            for (int i = 0; i < info->dlpi_phnum; ++i) {
                const auto& ph = info->dlpi_phdr[i];
                if (ph.p_type == PT_LOAD && (ph.p_flags & PF_R)) {
                    g_segs.push_back({info->dlpi_addr + ph.p_vaddr, info->dlpi_addr + ph.p_vaddr + ph.p_memsz, (ph.p_flags & PF_X) != 0});
                }
            }
            return 1;
        },
        nullptr);
    return !g_segs.empty();
}

bool findLibrary(std::uintptr_t& base, std::uintptr_t& end) {
    struct Result {
        std::uintptr_t base = 0;
        std::uintptr_t end = 0;
    } result;
    dl_iterate_phdr(
        [](dl_phdr_info* info, std::size_t, void* data) -> int {
            if (!info->dlpi_name || !std::strstr(info->dlpi_name, "libminecraftpe.so")) return 0;
            auto* r = static_cast<Result*>(data);
            r->base = info->dlpi_addr;
            std::uintptr_t top = 0;
            for (int i = 0; i < info->dlpi_phnum; ++i) {
                const auto& ph = info->dlpi_phdr[i];
                if (ph.p_type == PT_LOAD) {
                    const auto e = ph.p_vaddr + ph.p_memsz;
                    if (e > top) top = e;
                }
            }
            r->end = info->dlpi_addr + top;
            return 1;
        },
        &result);
    base = result.base;
    end = result.end;
    return result.base != 0;
}

void resolveClasses() {
    collectSegments();
    g_classes.clear();
    for (int i = 0; i < kClassCount; ++i) {
        ClassInfo ci;
        ci.name = kClasses[i].name;
        ci.type = kClasses[i].type;
        ci.mangled = std::to_string(std::strlen(kClasses[i].name)) + kClasses[i].name;
        g_classes.push_back(std::move(ci));
    }

    // 1) strings "NNNomeBlockActor\0": busca "BlockActor\0" e anda para tras ate o inicio da string
    static const char kNeedle[] = "BlockActor";  // 10 chars + NUL
    for (const Seg& seg : g_segs) {
        const std::uint8_t* b = reinterpret_cast<const std::uint8_t*>(seg.begin);
        const std::size_t len = seg.end - seg.begin;
        for (std::size_t i = 0; i + 11 <= len;) {
            const void* hit = std::memchr(b + i, 'B', len - i - 10);
            if (!hit) break;
            i = static_cast<const std::uint8_t*>(hit) - b;
            if (std::memcmp(b + i, kNeedle, 11) == 0) {
                std::size_t s = i;
                while (s > 0 && i - s < 40 && b[s - 1] != 0) --s;
                const char* str = reinterpret_cast<const char*>(b + s);
                for (auto& ci : g_classes) {
                    if (!ci.nameAddr && ci.mangled == str) ci.nameAddr = reinterpret_cast<std::uintptr_t>(str);
                }
            }
            ++i;
        }
    }
    // 2) typeinfo: qword aligned == nameAddr  -> typeinfo = &qword - 8
    // 3) vtable : qword == typeinfo, precedido de 0 (offset_to_top) e seguido de funcao da lib
    std::uintptr_t lo = ~0ull, hi = 0;
    for (auto& ci : g_classes) {
        if (!ci.nameAddr) continue;
        lo = std::min(lo, ci.nameAddr);
        hi = std::max(hi, ci.nameAddr);
    }
    if (hi) {
        for (const Seg& seg : g_segs) {
            const std::uint64_t* q = reinterpret_cast<const std::uint64_t*>((seg.begin + 7) & ~7ull);
            const std::uint64_t* qe = reinterpret_cast<const std::uint64_t*>(seg.end & ~7ull);
            for (; q < qe; ++q) {
                const std::uint64_t v = *q;
                if (v < lo || v > hi) continue;
                for (auto& ci : g_classes) {
                    if (ci.nameAddr == v && !ci.typeinfo) ci.typeinfo = reinterpret_cast<std::uintptr_t>(q) - 8;
                }
            }
        }
    }
    lo = ~0ull;
    hi = 0;
    for (auto& ci : g_classes) {
        if (!ci.typeinfo) continue;
        lo = std::min(lo, ci.typeinfo);
        hi = std::max(hi, ci.typeinfo);
    }
    if (hi) {
        for (const Seg& seg : g_segs) {
            const std::uint64_t* q = reinterpret_cast<const std::uint64_t*>((seg.begin + 7) & ~7ull);
            const std::uint64_t* qe = reinterpret_cast<const std::uint64_t*>(seg.end & ~7ull);
            const std::uint64_t* first = q;
            for (; q < qe; ++q) {
                const std::uint64_t v = *q;
                if (v < lo || v > hi) continue;
                for (auto& ci : g_classes) {
                    if (ci.typeinfo != v || ci.vtable) continue;
                    if (q == first || q + 1 >= qe) continue;
                    if (q[-1] != 0) continue;           // offset_to_top da vtable primaria
                    if (!inLib(q[1])) continue;         // primeira funcao virtual
                    ci.vtable = reinterpret_cast<std::uintptr_t>(q) + 8;
                }
            }
        }
    }
    for (const auto& ci : g_classes) {
        logf("  classe %-24s tipo=%-18s string=%s typeinfo=%s vtable=%s", ci.name, kTypeName[ci.type],
             ci.nameAddr ? "ok" : "NAO", ci.typeinfo ? "ok" : "NAO",
             ci.vtable ? "ok" : "NAO");
        if (ci.vtable) logf("      vtable = lib+0x%llx", (unsigned long long)(ci.vtable - g_base));
        ck("classe %s: string=%d typeinfo=%d vtable=%d", ci.name, ci.nameAddr ? 1 : 0, ci.typeinfo ? 1 : 0, ci.vtable ? 1 : 0);
    }
}

struct Region {
    std::uintptr_t begin, end;
};

std::vector<Region> heapRegions() {
    std::vector<Region> out;
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return out;
    char line[512];
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long long a = 0, b = 0;
        char perms[8]{};
        if (std::sscanf(line, "%llx-%llx %7s", &a, &b, perms) < 3) continue;
        if (perms[0] != 'r' || perms[1] != 'w' || perms[3] != 'p') continue;
        const char* path = line;  // pula os 5 primeiros campos: faixa perms offset dev inode
        for (int field = 0; field < 5; ++field) {
            while (*path && *path != ' ') ++path;
            while (*path == ' ') ++path;
        }
        const bool named = *path && *path != '\n';
        bool accept = !named;
        if (named) {
            accept = std::strncmp(path, "[heap]", 6) == 0 || std::strncmp(path, "[anon:scudo", 11) == 0 ||
                     std::strncmp(path, "[anon:libc_malloc", 17) == 0 || std::strncmp(path, "[anon:jemalloc", 14) == 0 ||
                     std::strncmp(path, "[anon:malloc", 12) == 0;
        }
        if (!accept) continue;
        out.push_back({static_cast<std::uintptr_t>(a), static_cast<std::uintptr_t>(b)});
    }
    std::fclose(f);
    return out;
}

struct Hit {
    std::uintptr_t addr;
    int type;
    std::uint8_t bytes[kObjBytes];
};

int g_posOff = -1;  // offset do BlockPos dentro do objeto (calibrado)

bool inRange(int x, int y, int z, const float cam[3], float reach) {
    if (y < -80 || y > 400) return false;
    if (std::fabs(static_cast<float>(x) - cam[0]) > reach) return false;
    if (std::fabs(static_cast<float>(z) - cam[2]) > reach) return false;
    return true;
}

void calibrate(const std::vector<Hit>& hits, const float cam[3]) {
    int bestOff = -1, bestScore = 0;
    std::string report;
    for (int off = 8; off + 12 <= kObjBytes; off += 4) {
        int score = 0;
        std::vector<std::uint64_t> seen;
        for (const Hit& h : hits) {
            int v[3];
            std::memcpy(v, h.bytes + off, sizeof(v));
            if (v[0] == 0 && v[1] == 0 && v[2] == 0) continue;
            if (!inRange(v[0], v[1], v[2], cam, 600.f)) continue;
            ++score;
        }
        if (score > 0) {
            char piece[32];
            std::snprintf(piece, sizeof(piece), " +0x%x:%d", off, score);
            report += piece;
        }
        if (score > bestScore) {
            bestScore = score;
            bestOff = off;  // empate: fica o menor offset
        }
    }
    logf("  calibracao: candidatos(offset:objetos)%s", report.c_str());
    ck("calibracao: melhor=+0x%x score=%d de %d objetos", bestOff, bestScore, (int)hits.size());
    const int need = std::max(1, static_cast<int>(hits.size()) / 2);
    if (bestOff >= 0 && bestScore >= need) {
        g_posOff = bestOff;
        logf("  calibracao: BlockPos em +0x%x (score %d/%d)", bestOff, bestScore, (int)hits.size());
    } else {
        logf("  calibracao: FALHOU (melhor +0x%x score %d de %d objetos)", bestOff, bestScore, (int)hits.size());
    }
}

void doScan(std::uint64_t scanNo) {
    const auto t0 = std::chrono::steady_clock::now();
    const std::uint64_t lrp = g_lrp.load();
    float cam[3]{};
    if (!lrp || !safeRead(lrp + kLrpCam, cam, sizeof(cam))) return;

    std::unordered_map<std::uintptr_t, int> vt;  // vtable -> tipo
    std::uintptr_t vlo = ~0ull, vhi = 0;
    for (const auto& ci : g_classes) {
        if (!ci.vtable) continue;
        vt[ci.vtable] = ci.type;
        vlo = std::min(vlo, ci.vtable);
        vhi = std::max(vhi, ci.vtable);
    }
    if (vt.empty()) return;

    setMark("S");
    const auto regions = heapRegions();
    std::vector<Hit> hits;
    std::vector<std::uint8_t> buf(1 << 20);
    std::uint64_t scannedBytes = 0;
    int failed = 0;
    for (const Region& r : regions) {
        for (std::uintptr_t a = r.begin; a < r.end; a += buf.size()) {
            const std::size_t len = std::min<std::size_t>(buf.size(), r.end - a);
            if (!bulkRead(a, buf.data(), len)) {
                ++failed;
                continue;
            }
            scannedBytes += len;
            const std::uint64_t* q = reinterpret_cast<const std::uint64_t*>(buf.data());
            const std::size_t n = len / 8;
            for (std::size_t i = 0; i < n; ++i) {
                const std::uint64_t v = q[i];
                if (v < vlo || v > vhi) continue;
                auto it = vt.find(static_cast<std::uintptr_t>(v));
                if (it == vt.end()) continue;
                const std::uintptr_t hitAddr = a + i * 8;
                const auto bufLo = reinterpret_cast<std::uintptr_t>(buf.data());
                if (hitAddr >= bufLo && hitAddr < bufLo + buf.size()) continue;  // nosso proprio buffer
                Hit h{};
                h.addr = hitAddr;
                h.type = it->second;
                hits.push_back(h);
                if (hits.size() > 20000) break;
            }
            if (hits.size() > 20000) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    setMark("-");

    // snapshot dos bytes de cada objeto
    std::vector<Hit> good;
    good.reserve(hits.size());
    for (Hit& h : hits) {
        if (!safeRead(h.addr, h.bytes, kObjBytes)) continue;
        std::uint64_t first = 0;
        std::memcpy(&first, h.bytes, 8);
        if (!vt.count(static_cast<std::uintptr_t>(first))) continue;  // mudou/liberado
        good.push_back(h);
    }

    if (g_posOff < 0 && !good.empty()) calibrate(good, cam);

    auto boxes = std::make_shared<std::vector<Box>>();
    int perType[kTypeCount]{};
    if (g_posOff >= 0) {
        for (const Hit& h : good) {
            int v[3];
            std::memcpy(v, h.bytes + g_posOff, sizeof(v));
            if (!inRange(v[0], v[1], v[2], cam, 400.f)) continue;
            bool dup = false;
            for (const Box& b : *boxes) {
                if (b.x == static_cast<float>(v[0]) && b.y == static_cast<float>(v[1]) && b.z == static_cast<float>(v[2])) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;
            boxes->push_back({static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2]), h.type});
            ++perType[h.type];
        }
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::string summary;
    for (int t = 0; t < kTypeCount; ++t) {
        char piece[48];
        std::snprintf(piece, sizeof(piece), " %s=%d", kTypeName[t], perType[t]);
        summary += piece;
    }
    logf("scan %llu: %.0f ms, %zu regioes (%.0f MB, falhas=%d), objetos=%zu validos=%zu caixas=%zu |%s | cam %.0f %.0f %.0f",
         (unsigned long long)scanNo, ms, regions.size(), scannedBytes / 1048576.0, failed, hits.size(), good.size(),
         boxes->size(), summary.c_str(), cam[0], cam[1], cam[2]);
    if (gDebug.load() && scanNo <= 3) {
        int shown = 0;
        for (const Hit& h : good) {
            if (shown++ >= 2) break;
            char hex[3 * 96 + 1]{};
            for (int i = 0; i < 96; ++i) std::snprintf(hex + i * 3, 4, "%02x ", h.bytes[i]);
            logf("  objeto @0x%llx tipo=%s bytes: %s", (unsigned long long)h.addr, kTypeName[h.type], hex);
        }
        int shown2 = 0;
        for (const Box& b : *boxes) {
            if (shown2++ >= 5) break;
            logf("  caixa %s em %.0f %.0f %.0f", kTypeName[b.type], b.x, b.y, b.z);
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_snapMutex);
        g_snap = boxes;
    }
    // apaga as copias dos objetos (senao a proxima varredura as acharia como "fantasmas")
    for (Hit& h : hits) std::memset(h.bytes, 0, sizeof(h.bytes));
    for (Hit& h : good) std::memset(h.bytes, 0, sizeof(h.bytes));
    std::fill(buf.begin(), buf.end(), static_cast<std::uint8_t>(0));
    asm volatile("" ::: "memory");
}

void scannerLoop() {
    // espera estar em um mundo (U conta frames so com mundo carregado)
    while (!g_stop.load() && (g_frames.load() < 300 || !g_lrp.load())) std::this_thread::sleep_for(std::chrono::milliseconds(500));
    if (g_stop.load()) return;
    logf("t=%.1fs: em um mundo, resolvendo classes (RTTI)", nowSeconds());
    setMark("S");
    resolveClasses();
    setMark("-");
    int found = 0;
    for (const auto& ci : g_classes) found += ci.vtable ? 1 : 0;
    logf("  %d de %d classes com vtable", found, kClassCount);
    std::uint64_t scanNo = 0;
    std::uint64_t lastFrames = 0;
    while (!g_stop.load()) {
        const std::uint64_t fr = g_frames.load();
        const bool anyType = [] {
            for (int i = 0; i < kTypeCount; ++i)
                if (gType[i].load()) return true;
            return false;
        }();
        if (gOn.load() && anyType && fr != lastFrames && !g_scanCrashed.load()) {
            lastFrames = fr;
            doScan(++scanNo);
        }
        for (int i = 0; i < gInterval.load() * 10 && !g_stop.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void reporterLoop() {
    for (int report = 0; report < 400 && !g_stop.load(); ++report) {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        std::string calls;
        for (int i = 0; i < kHooks; ++i) {
            char piece[64];
            std::snprintf(piece, sizeof(piece), " %s=%llu", kHookName[i], (unsigned long long)g_calls[i].load());
            calls += piece;
        }
        std::size_t boxes = 0;
        {
            std::lock_guard<std::mutex> lock(g_snapMutex);
            if (g_snap) boxes = g_snap->size();
        }
        logf("=== t=%.0fs chamadas:%s | frames=%llu desenhos=%llu skip=%d caixas=%zu material=%d(%s) matOk=%d%d%d%d",
             nowSeconds(), calls.c_str(), (unsigned long long)g_frames.load(), (unsigned long long)g_draws.load(),
             g_lastSkip.load(), boxes, gMat.load(), matNameOf(gMat.load()) ? matNameOf(gMat.load()) : "-", g_matOk[0], g_matOk[1],
             g_matOk[2], g_matOk[3]);
    }
}

void installAll() {
    bool expected = false;
    if (!g_installing.compare_exchange_strong(expected, true)) return;
    if (!findLibrary(g_base, g_end)) {
        g_installing.store(false);
        return;
    }
    g_log = std::fopen(KDIR "storageesp_log.txt", "w");
    g_ckFd = open(KDIR "storageesp_ck.txt", O_WRONLY | O_CREAT | O_APPEND, 0644);
    ck("=== sessao iniciada === base=0x%llx", (unsigned long long)g_base);
    attributeCrash();
    logf("StorageESP 0.1 alpha. base=0x%llx fim=0x%llx scanCrash=%d matBad=%d", (unsigned long long)g_base,
         (unsigned long long)g_end, g_scanCrashed.load() ? 1 : 0, g_matBad.load());

    void* detours[kHooks] = {reinterpret_cast<void*>(&detour<0>), reinterpret_cast<void*>(&detour<1>),
                             reinterpret_cast<void*>(&detour<2>), reinterpret_cast<void*>(&detour<3>),
                             reinterpret_cast<void*>(&detour<4>)};
    for (int i = 0; i < kHooks; ++i) {
        void* target = reinterpret_cast<void*>(g_base + kHookOff[i]);
        const int result = pl::memory::hook(target, detours[i], &g_orig[i]);
        logf("  hook %s @%p resultado=%d original=%p", kHookName[i], target, result, g_orig[i]);
    }
    g_installed.store(true);
    std::thread(reporterLoop).detach();
    std::thread(scannerLoop).detach();
}

void waitAndInstall() {
    for (int i = 0; i < 480 && !g_stop.load(); ++i) {  // ~2 min
        std::uintptr_t b = 0, e = 0;
        if (findLibrary(b, e)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            installAll();
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
}

// ---------------------------------------------------------------- mod
constexpr const char* kModuleId = "storageesp.module";
constexpr const char* kDistKey = "dist";
constexpr const char* kTracersKey = "tracers";
constexpr const char* kIntervalKey = "interval";
constexpr const char* kMaterialKey = "material";
constexpr const char* kDebugKey = "debug";

std::string b2s(bool v) { return v ? "true" : "false"; }

}  // namespace

class StorageEspMod {
public:
    static StorageEspMod& instance() {
        static StorageEspMod mod;
        return mod;
    }

    bool load() {
        loadConfig();
        return true;
    }

    bool enable() {
        loadConfig();
        auto builder = pl::modmenu::ModuleBuilder(kModuleId, "Storage ESP");
        builder.modId(ll::mod::NativeMod::current()->getId())
            .description("Contorna baus, barris, shulkers etc. (alpha). Veja kurumi/storageesp_log.txt")
            .defaultEnabled(true)
            .onToggle(onModuleToggle);
        for (int i = 0; i < kTypeCount; ++i)
            builder.config(kCfgKey[i], kCfgLabel[i], pl::modmenu::ConfigType::Toggle, b2s(gType[i].load()));
        const bool ok =
            builder
                .config(kDistKey, "Distancia maxima", pl::modmenu::ConfigType::SliderInt, std::to_string(gDist.load()), "16", "256")
                .config(kTracersKey, "Tracers (linha ate o container)", pl::modmenu::ConfigType::Toggle, b2s(gTracers.load()))
                .config(kIntervalKey, "Intervalo de varredura (s)", pl::modmenu::ConfigType::SliderInt, std::to_string(gInterval.load()), "2", "30")
                .config(kMaterialKey, "Material (0 box,1 overlay,2 name_tag,3 custom)", pl::modmenu::ConfigType::SliderInt,
                        std::to_string(gMat.load()), "0", "3")
                .config(kDebugKey, "Log detalhado", pl::modmenu::ConfigType::Toggle, b2s(gDebug.load()))
                .onConfigChanged(onConfigChanged)
                .registerModule();
        (void)ok;
        g_stop.store(false);
        std::thread(waitAndInstall).detach();
        return true;
    }

    bool disable() {
        g_stop.store(true);
        gOn.store(false);
        pl::modmenu::unregisterModule(kModuleId);
        return true;
    }

    bool unload() { return true; }

private:
    static void onModuleToggle(std::string_view moduleId, bool enabled) {
        if (moduleId != kModuleId) return;
        gOn.store(enabled);
    }

    static void onConfigChanged(std::string_view moduleId, std::string_view key, std::string_view value) {
        if (moduleId != kModuleId) return;
        const std::string k(key), v(value);
        for (int i = 0; i < kTypeCount; ++i) {
            if (k == kCfgKey[i]) {
                gType[i].store(parseBool(v, gType[i].load()));
                saveConfig();
                return;
            }
        }
        if (k == kDistKey) gDist.store(std::clamp(parseInt(v, gDist.load()), 16, 256));
        else if (k == kTracersKey) gTracers.store(parseBool(v, gTracers.load()));
        else if (k == kIntervalKey) gInterval.store(std::clamp(parseInt(v, gInterval.load()), 2, 30));
        else if (k == kMaterialKey) gMat.store(std::clamp(parseInt(v, gMat.load()), 0, kMatCount - 1));
        else if (k == kDebugKey) gDebug.store(parseBool(v, gDebug.load()));
        else return;
        saveConfig();
    }
};

PL_REGISTER_MOD(StorageEspMod, StorageEspMod::instance())
