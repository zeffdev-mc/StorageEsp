// StorageEsp 0.1 ALPHA - ESP de storages para Minecraft Bedrock 26.70 (LeviLauncher, arm64).
//
// Mostra baus, baus trapped, ender chest, barris, funis, fornalhas, shulker boxes (todas as cores)
// e dropper/dispenser atraves de paredes e terreno, com contorno (silhueta 3D) e tracer opcional.
//
// Como funciona:
//  * Hooks ja validados na 26.70 (U, D, R1, R2, T) dao camera, ScreenContext e tessellator.
//  * Os blocos sao achados com BlockSource::getBlock (sig do BedrockTools que bateu na 26.70) chamado
//    por fatias de tempo no inicio de cada frame (thread de render). O BlockSource vem do jogador
//    (caminho do BedrockTools) ou e capturado das chamadas reais do jogo.
//  * O nome do bloco e lido da BlockType; se o offset estiver errado ele se autocalibra e, se nao
//    conseguir, grava um dump em storageesp_ck.txt pra eu analisar (e eu peco o Zaphkiel).
//  * O desenho usa o material ui_fill_color (sem teste de profundidade, como o Trapline) e so
//    acontece logo apos o 1o evento de render do frame (os demais caem no HUD e bugam a hotbar).
//  * Protecao contra crash: marca em disco antes de cada passo arriscado; na proxima abertura o
//    passo que crashou e desligado sozinho.
//
// Arquivos (pasta kurumi/): storageesp_log.txt (a cada 3 s), storageesp_ck.txt (diagnostico,
// acumula), storageesp_config.txt (suas opcoes), storageesp_state.txt e storageesp_mark.txt (protecao).
#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#define KDIR "/storage/emulated/0/Android/media/org.levimc.launcher/kurumi/"

namespace {

// ---- enderecos da 26.70 (VA a partir da base da libminecraftpe.so) ----
constexpr std::uintptr_t kOffU = 0x7d42ecc;           // UpdatePlayerFromCamera(camera, component, player): 1x por frame
constexpr std::uintptr_t kOffD = 0xad74c0c;           // metodo do LevelRendererPlayer (x0 = LRP)
constexpr std::uintptr_t kOffR1 = 0xad0c18c;          // renderMeshImmediately
constexpr std::uintptr_t kOffR2 = 0xad0bca8;          // renderMeshImmediately variante 2
constexpr std::uintptr_t kOffT = 0xa1c7d40;           // Tessellator::begin
constexpr std::uintptr_t kOffG = 0xfc9f8c4;           // BlockSource::getBlock(BlockSource*, const BlockPos*)
constexpr std::uintptr_t kOffTessColor = 0xa1c82f4;   // Tessellator::color
constexpr std::uintptr_t kOffTessVertex = 0xa1c8590;  // Tessellator::vertex
constexpr std::uintptr_t kOffMatGroupSig = 0x8fa7300; // adrp+add -> global do RenderMaterialGroup

// ---- offsets de struct (26.6X do BedrockTools; camera e tessellator confirmados na 26.70) ----
constexpr std::size_t kLrpCam = 0x61c;
constexpr std::size_t kScTess = 0xB0;
constexpr std::size_t kScColorHolder = 0x30;
constexpr std::size_t kHolderDirty = 0x10;
constexpr std::size_t kMeshDataSize = 0x58;
constexpr std::size_t kGroupOffset = 32;
constexpr std::size_t kActorDimension = 0x1E0;
constexpr std::size_t kDimBlockSource = 208;
constexpr std::size_t kActorRotComp = 0x240;  // 26.70 (era 0x238 na 26.6X)
constexpr std::size_t kBsMinH = 0x42;
constexpr std::size_t kBsMaxH = 0x40;

constexpr int kHooks = 6;
constexpr int kU = 0, kD = 1, kR1 = 2, kR2 = 3, kT = 4, kG = 5;
constexpr const char* kHookName[kHooks] = {"U", "D", "R1", "R2", "T", "G"};
constexpr std::uintptr_t kHookOff[kHooks] = {kOffU, kOffD, kOffR1, kOffR2, kOffT, kOffG};

using Fn = std::uint64_t (*)(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t,
                             std::uint64_t, std::uint64_t, std::uint64_t);
using BeginFn = void (*)(void*, void*, int, int, int);
using ColorFn = void (*)(void*, float, float, float, float);
using VertexFn = void (*)(void*, float, float, float);
using RenderFn = void (*)(void*, void*, void*, char*);
struct BlockPos { int x, y, z; };
using GetBlockFn = const void* (*)(void*, const BlockPos*);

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

// Retorno por valor nao trivial => passado via ponteiro oculto (x8), como no jogo.
struct MaterialPtr {
    void* data[2]{nullptr, nullptr};
    MaterialPtr() = default;
    MaterialPtr(const MaterialPtr&) = delete;
    MaterialPtr& operator=(const MaterialPtr&) = delete;
    MaterialPtr(MaterialPtr&& o) noexcept : data{o.data[0], o.data[1]} { o.data[0] = o.data[1] = nullptr; }
    MaterialPtr& operator=(MaterialPtr&& o) noexcept {
        if (this != &o) {
            data[0] = o.data[0];
            data[1] = o.data[1];
            o.data[0] = o.data[1] = nullptr;
        }
        return *this;
    }
    ~MaterialPtr() {}
};

// ---- tipos de storage ----
enum Kind : std::uint8_t { K_NONE = 0, K_CHEST, K_TRAPPED, K_ENDER, K_BARREL, K_HOPPER, K_FURNACE, K_SHULKER, K_DROPPER, K_COUNT };
constexpr const char* kKindKey[K_COUNT] = {"", "chest", "trapped_chest", "ender_chest", "barrel", "hopper", "furnace", "shulker", "dropper"};
constexpr const char* kKindLabel[K_COUNT] = {"", "Bau", "Bau com armadilha", "Bau do Ender", "Barril", "Funil",
                                             "Fornalha (todas)", "Shulker Box (todas as cores)", "Dropper/Dispenser"};

const float kPal[][3] = {
    {0.90f, 0.45f, 0.10f},  // 0 marrom alaranjado (bau, trapped, barril)
    {0.35f, 0.35f, 0.38f},  // 1 cinza escuro (funil, fornalha, dropper)
    {0.60f, 0.25f, 0.90f},  // 2 ender chest
    {0.65f, 0.45f, 0.75f},  // 3 shulker sem cor
    {1.00f, 1.00f, 1.00f},  // 4 white
    {1.00f, 0.50f, 0.00f},  // 5 orange
    {0.80f, 0.30f, 0.80f},  // 6 magenta
    {0.40f, 0.70f, 1.00f},  // 7 light_blue
    {1.00f, 1.00f, 0.20f},  // 8 yellow
    {0.50f, 0.90f, 0.20f},  // 9 lime
    {1.00f, 0.60f, 0.80f},  // 10 pink
    {0.45f, 0.45f, 0.45f},  // 11 gray
    {0.75f, 0.75f, 0.75f},  // 12 light_gray / silver
    {0.10f, 0.70f, 0.70f},  // 13 cyan
    {0.50f, 0.20f, 0.80f},  // 14 purple
    {0.20f, 0.30f, 0.95f},  // 15 blue
    {0.55f, 0.32f, 0.15f},  // 16 brown
    {0.20f, 0.55f, 0.20f},  // 17 green
    {0.90f, 0.15f, 0.15f},  // 18 red
    {0.25f, 0.25f, 0.25f},  // 19 black
};
constexpr int kPalCount = 20;

struct Hit {
    int x, y, z;
    std::uint8_t kind, color;
};

// ---- estado global ----
void* g_orig[kHooks]{};
std::atomic<std::uint64_t> g_calls[kHooks]{};
std::atomic<int> g_renderTid{0};
thread_local bool t_inDraw = false;

std::uintptr_t g_base = 0, g_end = 0;
std::atomic_bool g_installed{false};
std::atomic_bool g_installing{false};
void* (*g_dlopenOriginal)(const char*, int) = nullptr;

// config (menu)
std::atomic_bool g_cfgEnabled{true};
std::atomic_bool g_cfgKind[K_COUNT];
std::atomic_bool g_cfgTracer{true};
std::atomic<int> g_cfgRadius{2048};
std::atomic<int> g_cfgYMax{160};

// estado de render (so a thread de render escreve)
std::uint64_t g_lrp = 0, g_sc = 0, g_tess = 0;
std::uint64_t g_lrpSeen = 0;
std::atomic<std::uint64_t> g_rEvt{0};
std::atomic<std::uint64_t> g_frames{0};
std::uint64_t g_worldFrames = 0;
double g_lastFrameMs = 0;
float g_cam[3]{};
bool g_haveCam = false;
std::uint64_t g_player = 0;       // ponteiro recebido em U (x2), mesmo se a rotacao nao for legivel
float g_pitch = 0, g_yaw = 0;
bool g_haveDir = false;

MaterialPtr g_fill;
bool g_fillOk = false;
const char* g_fillName = "";
bool g_matTried = false;

// fonte de blocos
struct Cap { std::uint64_t bs; std::uint32_t count; };
Cap g_caps[8];
int g_capN = 0;
std::uint32_t g_capTotal = 0;
bool g_capOn = true;
std::uint64_t g_bs = 0;
const void* g_air = nullptr;
int g_minY = -64, g_maxH = 320;
std::string g_bsOrigin;

// nome do bloco
std::unordered_map<std::uint64_t, std::uint16_t> g_cls;  // Block* -> kind | (cor << 8)
int g_typeOff = 0x68, g_nameOff = 0x90;  // 0x90 confirmado pela calibracao na 26.70
bool g_nameCalibrated = false, g_nameBroken = false;
std::vector<std::uint64_t> g_samples;
std::atomic<int> g_nameValid{0}, g_nameInvalid{0};

// scan
struct ScanState {
    int centerCx = INT_MIN, centerCz = INT_MIN, radiusChunks = 0, nSub = 0;
    std::vector<std::pair<int, int>> order;
    std::size_t ci = 0;
    int sy = 0, li = 0;
    bool passDone = false;
    double nextPassAt = 0;
    std::vector<Hit> cur;
    std::uint64_t passes = 0;
    bool chunkChecked = false, chunkLoaded = false;
} g_scan;
std::unordered_map<std::uint64_t, std::vector<Hit>> g_results;
std::mutex g_snapMutex;
std::shared_ptr<const std::vector<Hit>> g_snap;
double g_lastSnapMs = 0;
bool g_snapDirty = false;
std::atomic<std::uint64_t> g_scanCalls{0};
std::atomic<int> g_scanMsX100{0};
std::atomic<int> g_drawnLast{0};
std::atomic<std::uint64_t> g_drawMiss{0};  // frames em que nenhuma chamada de render foi valida pro desenho
bool g_drewFrame = false;
std::atomic<std::uint64_t> g_drawViaD{0};   // frames desenhados pelo fallback do hook D (sem contorno de selecao)
std::uint64_t g_worldSc = 0, g_worldTess = 0;  // ScreenContext/tess do passe do mundo (ultimo desenho bem sucedido)
std::atomic<int> g_snapCount{0};

// protecao contra crash
int g_scanCrash = 0, g_drawCrash = 0, g_skipA = 0;
unsigned g_badMat = 0;

FILE* g_log = nullptr;
std::mutex g_logMutex;
int g_ckFd = -1, g_markFd = -1;
std::atomic<int> g_ckBudget{900};
std::string g_cfgPath = KDIR "storageesp_config.txt";

double nowMs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) / 1.0e6;
}
double g_startMs = nowMs();

int myTid() {
    static thread_local int t = 0;
    if (!t) t = static_cast<int>(syscall(SYS_gettid));
    return t;
}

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
}

// Marca de "passo em andamento": fica no page cache do kernel, sobrevive ao crash do app.
void setMark(const char* tag) {
    if (g_markFd < 0) return;
    char buffer[16];
    std::memset(buffer, ' ', sizeof(buffer));
    const std::size_t n = std::strlen(tag) < 14 ? std::strlen(tag) : 14;
    std::memcpy(buffer, tag, n);
    buffer[15] = '\n';
    (void)!pwrite(g_markFd, buffer, sizeof(buffer), 0);
}

void saveState() {
    char buffer[128];
    const int n = std::snprintf(buffer, sizeof(buffer), "scancrash=%d\ndrawcrash=%d\nskipa=%d\nbadmat=%u\n", g_scanCrash,
                                g_drawCrash, g_skipA, g_badMat);
    const int fd = open(KDIR "storageesp_state.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    (void)!write(fd, buffer, static_cast<size_t>(n));
    close(fd);
}

void loadStateAndAttributeCrash() {
    if (FILE* f = std::fopen(KDIR "storageesp_state.txt", "r")) {
        char line[96];
        while (std::fgets(line, sizeof(line), f)) {
            int v = 0;
            unsigned u = 0;
            if (std::sscanf(line, "scancrash=%d", &v) == 1) g_scanCrash = v;
            else if (std::sscanf(line, "drawcrash=%d", &v) == 1) g_drawCrash = v;
            else if (std::sscanf(line, "skipa=%d", &v) == 1) g_skipA = v;
            else if (std::sscanf(line, "badmat=%u", &u) == 1) g_badMat = u;
        }
        std::fclose(f);
    }
    g_markFd = open(KDIR "storageesp_mark.txt", O_RDWR | O_CREAT, 0644);
    if (g_markFd < 0) return;
    char buffer[16]{};
    const auto n = pread(g_markFd, buffer, sizeof(buffer) - 1, 0);
    if (n > 0) {
        const char tag = buffer[0];
        if (tag == 'S') {
            ++g_scanCrash;
            ck("CRASH na sessao anterior durante o SCAN (total %d)%s", g_scanCrash,
               g_scanCrash >= 2 ? " -> scan desligado" : " -> vai usar so o BlockSource capturado");
            if (g_scanCrash == 1) g_skipA = 1;
        } else if (tag == 'A') {
            g_skipA = 1;
            ck("CRASH na sessao anterior ao testar o BlockSource do jogador -> pula esse caminho");
        } else if (tag == 'W') {
            ++g_drawCrash;
            ck("CRASH na sessao anterior durante o DESENHO (total %d)%s", g_drawCrash,
               g_drawCrash >= 2 ? " -> ESP desligado" : " -> tracer desligado");
        } else if (tag == 'M') {
            const int idx = buffer[2] >= '0' && buffer[2] <= '9' ? buffer[2] - '0' : -1;
            if (idx >= 0) {
                g_badMat |= 1u << idx;
                ck("CRASH na sessao anterior ao resolver o material #%d -> pulado", idx);
            }
        }
    }
    saveState();
    setMark("-");
}

bool inLib(std::uint64_t p) { return g_base && p >= g_base && p < g_end; }

bool plausible(std::uint64_t pointer) {
    const std::uint64_t untagged = pointer & 0x00ffffffffffffffull;
    return untagged > 0x10000 && untagged < 0x0001000000000000ull;
}

// Leitura segura: o kernel recusa o write() se o ponteiro for invalido.
bool safeRead(std::uint64_t address, void* out, std::size_t size) {
    static int fds[2] = {-1, -1};
    static std::once_flag once;
    std::call_once(once, [] {
        if (pipe(fds) == 0) {
            fcntl(fds[0], F_SETFL, O_NONBLOCK);
            fcntl(fds[1], F_SETFL, O_NONBLOCK);
        }
    });
    if (fds[0] < 0 || size == 0 || size > 4096) return false;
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

// Copiado do BedrockTools: decodifica adrp+add e devolve o endereco da global.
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

// ---------------------------------------------------------------- config / persistencia
void saveConfig() {
    FILE* f = std::fopen(g_cfgPath.c_str(), "w");
    if (!f) return;
    std::fprintf(f, "enabled=%d\n", g_cfgEnabled.load() ? 1 : 0);
    for (int k = 1; k < K_COUNT; ++k) std::fprintf(f, "%s=%d\n", kKindKey[k], g_cfgKind[k].load() ? 1 : 0);
    std::fprintf(f, "distance=%d\nscan_ymax=%d\ntracer=%d\n", g_cfgRadius.load(), g_cfgYMax.load(), g_cfgTracer.load() ? 1 : 0);
    std::fclose(f);
}

void loadConfig() {
    for (int k = 0; k < K_COUNT; ++k) g_cfgKind[k].store(true);
    FILE* f = std::fopen(g_cfgPath.c_str(), "r");
    if (!f) return;
    char line[96];
    while (std::fgets(line, sizeof(line), f)) {
        char key[48]{};
        int v = 0;
        if (std::sscanf(line, "%47[^=]=%d", key, &v) != 2) continue;
        const std::string_view name(key);
        if (name == "enabled") g_cfgEnabled.store(v != 0);
        else if (name == "distance") g_cfgRadius.store(std::clamp(v, 16, 2048));
        else if (name == "scan_ymax") g_cfgYMax.store(std::clamp(v, 0, 320));
        else if (name == "tracer") g_cfgTracer.store(v != 0);
        else
            for (int k = 1; k < K_COUNT; ++k)
                if (name == kKindKey[k]) g_cfgKind[k].store(v != 0);
    }
    std::fclose(f);
}

bool parseBool(std::string_view v) { return v == "true" || v == "1" || v == "on"; }
int parseInt(std::string_view v, int fallback) {
    char buffer[24]{};
    std::memcpy(buffer, v.data(), std::min<std::size_t>(v.size(), sizeof(buffer) - 1));
    char* end = nullptr;
    const double d = std::strtod(buffer, &end);
    return end == buffer ? fallback : static_cast<int>(d);
}

constexpr const char* kModuleId = "storageesp";

void onToggle(std::string_view, bool enabled) {
    g_cfgEnabled.store(enabled);
    saveConfig();
}

void onConfig(std::string_view, std::string_view key, std::string_view value) {
    if (key == "distance") g_cfgRadius.store(std::clamp(parseInt(value, 2048), 16, 2048));
    else if (key == "scan_ymax") g_cfgYMax.store(std::clamp(parseInt(value, 160), 0, 320));
    else if (key == "tracer") g_cfgTracer.store(parseBool(value));
    else
        for (int k = 1; k < K_COUNT; ++k)
            if (key == kKindKey[k]) g_cfgKind[k].store(parseBool(value));
    saveConfig();
}

void registerMenu() {
    pl::modmenu::ModuleBuilder builder(kModuleId, "Storage ESP");
    builder.description("Mostra storages (baus, barris, funis, fornalhas, shulkers...) atraves das paredes")
        .defaultEnabled(g_cfgEnabled.load())
        .onToggle(onToggle)
        .onConfigChanged(onConfig);
    for (int k = 1; k < K_COUNT; ++k)
        builder.config(kKindKey[k], kKindLabel[k], pl::modmenu::ConfigType::Toggle, g_cfgKind[k].load() ? "true" : "false");
    builder.config("distance", "Distancia maxima (blocos, 2048 = tudo carregado)", pl::modmenu::ConfigType::SliderInt, std::to_string(g_cfgRadius.load()), "16", "2048");
    builder.config("scan_ymax", "Altura maxima da busca (Y)", pl::modmenu::ConfigType::SliderInt, std::to_string(g_cfgYMax.load()), "0", "320");
    builder.config("tracer", "Tracer", pl::modmenu::ConfigType::Toggle, g_cfgTracer.load() ? "true" : "false");
    const bool ok = builder.registerModule();
    ck("menu: registerModule=%d", ok ? 1 : 0);
}

// ---------------------------------------------------------------- nome do bloco
// Interpreta um std::string do libc++ (layout curto/longo) em `address`.
bool readStdString(std::uint64_t address, char* out, std::size_t& len) {
    std::uint8_t raw[24]{};
    if (!plausible(address) || !safeRead(address, raw, sizeof(raw))) return false;
    if (raw[0] & 1) {  // forma longa: cap|1, size, ptr
        std::uint64_t size = 0, ptr = 0;
        std::memcpy(&size, raw + 8, 8);
        std::memcpy(&ptr, raw + 16, 8);
        if (size == 0 || size > 80 || !plausible(ptr)) return false;
        if (!safeRead(ptr, out, size)) return false;
        len = size;
    } else {  // forma curta
       