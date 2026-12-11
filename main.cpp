// BetterOres 0.2 ALPHA - ESP de minerios para Minecraft Bedrock 26.70 (LeviLauncher, arm64).
//
// Mostra todos os minerios (normais e deepslate), nether gold, quartzo, ancient debris, netherite block e blocos de
// minerio (coal/iron/copper/gold/redstone/lapis/diamond/emerald e os raw) atraves de paredes e terreno, com contorno
// (silhueta 3D) e tracer opcional. Fork do StorageEsp: so mudam nomes, lista de blocos e cores; hooks, signatures e
// offsets sao os mesmos. Inclui a opcao Fullbright (portada do BedrockTools) e raio de 16 a 256 blocos.
//
// Como funciona:
//  * Hooks ja validados na 26.70 (U, D, R1, R2, T) dao camera, ScreenContext e tessellator.
//  * Os blocos sao achados com BlockSource::getBlock (sig do BedrockTools que bateu na 26.70) chamado
//    por fatias de tempo no inicio de cada frame (thread de render). O BlockSource vem do jogador
//    (caminho do BedrockTools) ou e capturado das chamadas reais do jogo.
//  * O nome do bloco e lido da BlockType; se o offset estiver errado ele se autocalibra e, se nao
//    conseguir, grava um dump em betterores_ck.txt pra eu analisar (e eu peco o Zaphkiel).
//  * O desenho usa o material ui_fill_color (sem teste de profundidade, como o Trapline) e so
//    acontece logo apos o 1o evento de render do frame (os demais caem no HUD e bugam a hotbar).
//  * Protecao contra crash: marca em disco antes de cada passo arriscado; na proxima abertura o
//    passo que crashou e desligado sozinho.
//
// Arquivos (pasta kurumi/): betterores_log.txt (a cada 3 s), betterores_ck.txt (diagnostico,
// acumula), betterores_config.txt (suas opcoes), betterores_state.txt e betterores_mark.txt (protecao).
#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>
#include <pl/memory/Signature.hpp>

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
#include <sys/mman.h>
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

// ---- tipos de minerio ----
enum Kind : std::uint8_t { K_NONE = 0, K_COAL, K_IRON, K_COPPER, K_GOLD, K_REDSTONE, K_LAPIS, K_DIAMOND, K_EMERALD,
                           K_NGOLD, K_QUARTZ, K_DEBRIS, K_NETHERITE, K_BLOCKS, K_COUNT };
constexpr const char* kKindKey[K_COUNT] = {"", "coal", "iron", "copper", "gold", "redstone", "lapis", "diamond", "emerald",
                                           "nether_gold", "quartz", "ancient_debris", "netherite_block", "ore_blocks"};
constexpr const char* kKindLabel[K_COUNT] = {"", "Carvao (coal)", "Ferro (iron)", "Cobre (copper)", "Ouro (gold)",
                                             "Redstone", "Lapis lazuli", "Diamante", "Esmeralda", "Ouro do Nether",
                                             "Quartzo do Nether", "Ancient Debris", "Bloco de Netherite",
                                             "Blocos de minerio (coal/iron/copper/gold/redstone/lapis/diamond/emerald/raw)"};

// A paleta tem uma cor por minerio; kind 1..12 usam o indice kind-1, K_BLOCKS usa a cor do metal (h.color).
const float kPal[][3] = {
    {0.30f, 0.30f, 0.32f},  // 0 coal
    {0.85f, 0.65f, 0.55f},  // 1 iron
    {0.90f, 0.45f, 0.25f},  // 2 copper
    {1.00f, 0.85f, 0.10f},  // 3 gold
    {1.00f, 0.10f, 0.10f},  // 4 redstone
    {0.15f, 0.30f, 0.95f},  // 5 lapis
    {0.20f, 0.95f, 0.95f},  // 6 diamond
    {0.10f, 0.90f, 0.30f},  // 7 emerald
    {1.00f, 0.65f, 0.00f},  // 8 nether gold
    {0.95f, 0.95f, 0.90f},  // 9 quartz
    {0.60f, 0.30f, 0.20f},  // 10 ancient debris
    {0.55f, 0.30f, 0.70f},  // 11 netherite block
};
constexpr int kPalCount = 12;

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
std::atomic<int> g_cfgRadius{256};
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
std::string g_cfgPath = KDIR "betterores_config.txt";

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
    const int fd = open(KDIR "betterores_state.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    (void)!write(fd, buffer, static_cast<size_t>(n));
    close(fd);
}

void loadStateAndAttributeCrash() {
    if (FILE* f = std::fopen(KDIR "betterores_state.txt", "r")) {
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
    g_markFd = open(KDIR "betterores_mark.txt", O_RDWR | O_CREAT, 0644);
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

// ---------------------------------------------------------------- Fullbright (modulo do BedrockTools)
// Mesmo metodo e mesma signature do fullbright do BedrockTools: a funcao achada passa a devolver 1000.0f
// (movz w0,#0x447a,lsl#16 ; fmov s0,w0 ; ret), deixando o brilho no maximo em todo lugar.
constexpr const char* kFullbrightSig =
    "? ? ? A9 FD 03 00 91 ? ? ? F9 ? ? ? 52 ? ? ? F9 00 01 3F D6 ? ? ? A8 ? ? ? ? ? ? ? A9 ? ? ? F9 FD 03 00 91 ? ? ? F9 "
    "F3 03 01 2A ? ? ? 52 ? ? ? F9 00 01 3F D6 E1 03 13 2A ? ? ? F9 ? ? ? A8 ? ? ? ? ? ? ? A9 ? ? ? A9";
constexpr std::size_t kFbPatchSize = 12;

std::atomic_bool g_cfgFullbright{false};
std::mutex g_fbMutex;
void* g_fbTarget = nullptr;
std::uint8_t g_fbOrig[kFbPatchSize]{};
bool g_fbPatched = false;

// Igual ao patchMemory do BedrockTools.
bool patchCode(void* address, const void* data, std::size_t size) {
    if (!address || !data || size == 0) return false;
    const long pageSizeValue = sysconf(_SC_PAGESIZE);
    if (pageSizeValue <= 0) return false;
    const auto pageSize = static_cast<std::uintptr_t>(pageSizeValue);
    const auto start = reinterpret_cast<std::uintptr_t>(address);
    const auto pageStart = start & ~(pageSize - 1);
    const auto pageEnd = (start + size + pageSize - 1) & ~(pageSize - 1);
    const auto protectSize = static_cast<std::size_t>(pageEnd - pageStart);
    if (mprotect(reinterpret_cast<void*>(pageStart), protectSize, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return false;
    std::memcpy(address, data, size);
    __builtin___clear_cache(static_cast<char*>(address), static_cast<char*>(address) + size);
    mprotect(reinterpret_cast<void*>(pageStart), protectSize, PROT_READ | PROT_EXEC);
    return true;
}

// Chamar com g_fbMutex travado.
void fbApplyLocked(bool on) {
    if (!g_fbTarget) return;
    if (on && !g_fbPatched) {
        static const std::uint8_t patch[kFbPatchSize] = {0x40, 0x8F, 0xA8, 0x52, 0x00, 0x00, 0x27, 0x1E, 0xC0, 0x03, 0x5F, 0xD6};
        std::memcpy(g_fbOrig, g_fbTarget, kFbPatchSize);
        if (patchCode(g_fbTarget, patch, kFbPatchSize)) {
            g_fbPatched = true;
            logf("fullbright: ligado @%p", g_fbTarget);
        } else {
            logf("fullbright: falhou ao aplicar o patch");
        }
    } else if (!on && g_fbPatched) {
        if (patchCode(g_fbTarget, g_fbOrig, kFbPatchSize)) {
            g_fbPatched = false;
            logf("fullbright: desligado");
        }
    }
}

void setFullbright(bool on) {
    g_cfgFullbright.store(on);
    std::lock_guard<std::mutex> lock(g_fbMutex);
    fbApplyLocked(on);
}

void fullbrightResolveThread() {
    std::vector<std::string> patterns{kFullbrightSig};
    const auto resolved = pl::memory::resolveSignatures(patterns, "libminecraftpe.so");
    const auto it = resolved.find(std::string(kFullbrightSig));
    std::lock_guard<std::mutex> lock(g_fbMutex);
    if (it != resolved.end() && it->second) {
        g_fbTarget = reinterpret_cast<void*>(it->second);
        logf("fullbright: signature achada @%p", g_fbTarget);
        if (g_cfgFullbright.load()) fbApplyLocked(true);
    } else {
        logf("fullbright: signature NAO achada (a opcao nao vai ter efeito nesta versao)");
    }
}

// ---------------------------------------------------------------- config / persistencia
void saveConfig() {
    FILE* f = std::fopen(g_cfgPath.c_str(), "w");
    if (!f) return;
    std::fprintf(f, "enabled=%d\n", g_cfgEnabled.load() ? 1 : 0);
    std::fprintf(f, "fullbright=%d\n", g_cfgFullbright.load() ? 1 : 0);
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
        else if (name == "fullbright") g_cfgFullbright.store(v != 0);
        else if (name == "distance") g_cfgRadius.store(std::clamp(v, 16, 256));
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

constexpr const char* kModuleId = "betterores";

void onToggle(std::string_view, bool enabled) {
    g_cfgEnabled.store(enabled);
    saveConfig();
}

void onConfig(std::string_view, std::string_view key, std::string_view value) {
    if (key == "fullbright") setFullbright(parseBool(value));
    else if (key == "distance") g_cfgRadius.store(std::clamp(parseInt(value, 256), 16, 256));
    else if (key == "scan_ymax") g_cfgYMax.store(std::clamp(parseInt(value, 160), 0, 320));
    else if (key == "tracer") g_cfgTracer.store(parseBool(value));
    else
        for (int k = 1; k < K_COUNT; ++k)
            if (key == kKindKey[k]) g_cfgKind[k].store(parseBool(value));
    saveConfig();
}

void registerMenu() {
    pl::modmenu::ModuleBuilder builder(kModuleId, "Better Ores");
    builder.description("Mostra minerios (coal, iron, copper, gold, redstone, lapis, diamond, emerald, nether gold, quartz, ancient debris, netherite e blocos) atraves das paredes")
        .defaultEnabled(g_cfgEnabled.load())
        .onToggle(onToggle)
        .onConfigChanged(onConfig);
    for (int k = 1; k < K_COUNT; ++k)
        builder.config(kKindKey[k], kKindLabel[k], pl::modmenu::ConfigType::Toggle, g_cfgKind[k].load() ? "true" : "false");
    builder.config("fullbright", "Fullbright (brilho maximo, sem escuridao)", pl::modmenu::ConfigType::Toggle, g_cfgFullbright.load() ? "true" : "false");
    builder.config("distance", "Distancia maxima (blocos, 16 a 256)", pl::modmenu::ConfigType::SliderInt, std::to_string(g_cfgRadius.load()), "16", "256");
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
        const std::size_t size = raw[0] >> 1;
        if (size == 0 || size > 22) return false;
        std::memcpy(out, raw + 1, size);
        len = size;
    }
    out[len] = 0;
    return true;
}

bool validName(const char* s, std::size_t len) {
    if (len < 3 || len > 80) return false;
    bool letter = false;
    for (std::size_t i = 0; i < len; ++i) {
        const char c = s[i];
        if (c >= 'a' && c <= 'z') letter = true;
        else if (!((c >= '0' && c <= '9') || c == '_' || c == ':' || c == '.' || c == '-')) return false;
    }
    return letter;
}

bool readBlockNameWith(std::uint64_t block, int typeOff, int nameOff, char* out, std::size_t& len) {
    std::uint64_t type = 0;
    if (!readQword(block + typeOff, type) || !plausible(type)) return false;
    if (!readStdString(type + nameOff, out, len)) return false;
    return validName(out, len);
}

std::uint16_t mk(Kind k, int color) { return static_cast<std::uint16_t>(k | (color << 8)); }

bool startsWith(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.substr(0, p.size()) == p; }
bool endsWith(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.substr(s.size() - p.size()) == p; }

std::uint16_t classifyName(std::string_view n) {
    if (startsWith(n, "minecraft:")) n.remove_prefix(10);
    if (startsWith(n, "lit_")) n.remove_prefix(4);        // lit_redstone_ore, lit_deepslate_redstone_ore
    if (startsWith(n, "deepslate_")) n.remove_prefix(10);  // todas as variantes deepslate contam como o minerio normal

    // minerios (normais e deepslate)
    if (endsWith(n, "_ore")) {
        const std::string_view b = n.substr(0, n.size() - 4);
        if (b == "coal") return mk(K_COAL, 0);
        if (b == "iron") return mk(K_IRON, 0);
        if (b == "copper") return mk(K_COPPER, 0);
        if (b == "gold") return mk(K_GOLD, 0);
        if (b == "redstone") return mk(K_REDSTONE, 0);
        if (b == "lapis") return mk(K_LAPIS, 0);
        if (b == "diamond") return mk(K_DIAMOND, 0);
        if (b == "emerald") return mk(K_EMERALD, 0);
        if (b == "nether_gold") return mk(K_NGOLD, 0);
        if (b == "quartz") return mk(K_QUARTZ, 0);
        return 0;
    }
    if (n == "ancient_debris") return mk(K_DEBRIS, 0);
    if (n == "netherite_block") return mk(K_NETHERITE, 0);

    // blocos de minerio (cor = indice do metal na paleta)
    if (n == "coal_block") return mk(K_BLOCKS, 0);
    if (n == "iron_block" || n == "raw_iron_block") return mk(K_BLOCKS, 1);
    if (n == "gold_block" || n == "raw_gold_block") return mk(K_BLOCKS, 3);
    if (n == "redstone_block") return mk(K_BLOCKS, 4);
    if (n == "lapis_block") return mk(K_BLOCKS, 5);
    if (n == "diamond_block") return mk(K_BLOCKS, 6);
    if (n == "emerald_block") return mk(K_BLOCKS, 7);
    if (n == "raw_copper_block") return mk(K_BLOCKS, 2);
    {
        // bloco de cobre e suas variantes (oxidacao / waxed)
        std::string_view c = n;
        if (startsWith(c, "waxed_")) c.remove_prefix(6);
        if (startsWith(c, "exposed_")) c.remove_prefix(8);
        else if (startsWith(c, "weathered_")) c.remove_prefix(10);
        else if (startsWith(c, "oxidized_")) c.remove_prefix(9);
        if (c == "copper_block" || c == "copper") return mk(K_BLOCKS, 2);
    }
    return 0;
}

// Dump em linhas de 64 bytes (o ck corta linhas acima de ~400 caracteres).
void ckHex(const std::uint8_t* data, std::size_t size) {
    char line[160];
    for (std::size_t off = 0; off < size; off += 64) {
        int n = std::snprintf(line, sizeof(line), "    +%03zx ", off);
        for (std::size_t j = off; j < off + 64 && j < size; ++j)
            n += std::snprintf(line + n, sizeof(line) - n, "%02x", data[j]);
        ck("%s", line);
    }
}

// Procura (typeOff, nameOff) que leem nomes validos em varios blocos amostrados.
void calibrateName() {
    static const int typeOffs[] = {0x68, 0x60, 0x70, 0x58, 0x78, 0x50, 0x80, 0x48, 0x88, 0x40, 0x90, 0x38, 0x98, 0xa0, 0xa8, 0xb0};
    int bestT = -1, bestN = -1, best = 0;
    char buffer[96];
    std::size_t len = 0;
    for (int t : typeOffs) {
        for (int n = 0; n <= 0x300; n += 8) {
            int ok = 0;
            for (std::uint64_t b : g_samples)
                if (readBlockNameWith(b, t, n, buffer, len)) ++ok;
            if (ok > best) {
                best = ok;
                bestT = t;
                bestN = n;
            }
        }
    }
    ck("calibracao do nome: melhor typeOff=0x%x nameOff=0x%x validos=%d/%d", bestT, bestN, best, (int)g_samples.size());
    if (best * 4 >= static_cast<int>(g_samples.size()) * 3) {
        g_typeOff = bestT;
        g_nameOff = bestN;
        g_nameCalibrated = true;
        g_cls.clear();
    } else {
        g_nameBroken = true;
        ck("calibracao FALHOU: nao achei o nome dos blocos. Dump pra analise (peca o Zaphkiel):");
        for (std::size_t i = 0; i < g_samples.size() && i < 6; ++i) {
            std::uint8_t raw[0x100]{};
            if (safeRead(g_samples[i], raw, sizeof(raw))) {
                ck("  Block %p:", reinterpret_cast<void*>(g_samples[i]));
                ckHex(raw, sizeof(raw));
                std::uint64_t type = 0;
                std::memcpy(&type, raw + 0x68, 8);
                std::uint8_t traw[0x200]{};
                if (plausible(type) && safeRead(type, traw, sizeof(traw))) {
                    ck("  type(+0x68) %p:", reinterpret_cast<void*>(type));
                    ckHex(traw, sizeof(traw));
                }
            }
        }
    }
}

std::uint16_t classifyBlock(const void* blockPtr) {
    const std::uint64_t b = reinterpret_cast<std::uint64_t>(blockPtr);
    auto it = g_cls.find(b);
    if (it != g_cls.end()) return it->second;
    std::uint16_t result = 0;
    char buffer[96];
    std::size_t len = 0;
    if (!g_nameBroken) {
        if (readBlockNameWith(b, g_typeOff, g_nameOff, buffer, len)) {
            g_nameValid.fetch_add(1);
            result = classifyName(std::string_view(buffer, len));
        } else {
            g_nameInvalid.fetch_add(1);
            if (!g_nameCalibrated && g_samples.size() < 24) g_samples.push_back(b);
            if (!g_nameCalibrated && g_samples.size() >= 24 && g_nameValid.load() < 8) calibrateName();
        }
    }
    g_cls.emplace(b, result);
    return result;
}

// ---------------------------------------------------------------- materiais
void resolveMaterials() {
    g_matTried = true;
    ck("resolveMaterials: inicio");
    std::uint32_t words[2]{};
    if (!safeRead(g_base + kOffMatGroupSig, words, sizeof(words))) {
        ck("resolveMaterials: nao leu a sig");
        return;
    }
    const std::uintptr_t global = resolveADRP(reinterpret_cast<std::uint32_t*>(g_base + kOffMatGroupSig), 2, 0);
    if (!global) {
        ck("resolveMaterials: ADRP nao decodificou");
        return;
    }
    const std::uintptr_t group = global + kGroupOffset;
    std::uint64_t vtable = 0, fn = 0;
    if (!readQword(group, vtable) || !readQword(vtable + 16, fn) || !inLib(vtable) || !inLib(fn)) {
        ck("resolveMaterials: grupo invalido (vtable=0x%llx fn=0x%llx)", (unsigned long long)vtable, (unsigned long long)fn);
        return;
    }
    using GetMat = MaterialPtr (*)(void*, const HashedString*);
    static const char* const names[] = {"ui_fill_color", "ui_textured_and_glcolor", "debug_filled_box", "selection_box"};
    for (int i = 0; i < 4; ++i) {
        if (g_badMat & (1u << i)) continue;
        char tag[8];
        std::snprintf(tag, sizeof(tag), "M:%d", i);
        setMark(tag);
        HashedString name(names[i]);
        MaterialPtr m = reinterpret_cast<GetMat>(fn)(reinterpret_cast<void*>(group), &name);
        setMark("-");
        ck("resolveMaterials: %s -> data0=%p", names[i], m.data[0]);
        if (m.data[0]) {
            g_fill = std::move(m);
            g_fillOk = true;
            g_fillName = names[i];
            ck("resolveMaterials: usando %s", names[i]);
            return;
        }
    }
}

// ---------------------------------------------------------------- fonte de blocos e scan
GetBlockFn getBlockFn() { return reinterpret_cast<GetBlockFn>(g_orig[kG]); }

bool plausibleBlockPtr(const void* p) { return plausible(reinterpret_cast<std::uint64_t>(p)); }

bool testSource(std::uint64_t bs) {
    std::uint64_t vt = 0;
    if (!readQword(bs, vt) || !inLib(vt)) return false;
    const BlockPos high{0, 32767, 0};
    const void* air = getBlockFn()(reinterpret_cast<void*>(bs), &high);
    if (!plausibleBlockPtr(air)) return false;
    const int fx = static_cast<int>(std::floor(g_cam[0])), fy = static_cast<int>(std::floor(g_cam[1])),
              fz = static_cast<int>(std::floor(g_cam[2]));
    const BlockPos probes[3] = {{fx, fy - 2, fz}, {fx, fy - 4, fz}, {fx, -62, fz}};
    int solid = 0;
    for (const auto& p : probes) {
        const void* b = getBlockFn()(reinterpret_cast<void*>(bs), &p);
        if (plausibleBlockPtr(b) && b != air) ++solid;
    }
    return solid >= 1;
}

void chooseSource() {
    if (!g_orig[kG]) {
        ck("chooseSource: hook do getBlock nao instalado");
        return;
    }
    struct Cand { std::uint64_t bs; const char* origin; };
    std::vector<Cand> cands;
    if (!g_skipA && g_player) {
        std::uint64_t dim = 0, bs = 0;
        if (readQword(g_player + kActorDimension, dim) && plausible(dim) && readQword(dim + kDimBlockSource, bs) && plausible(bs))
            cands.push_back({bs, "jogador->dimensao"});
    }
    std::vector<Cap> caps(g_caps, g_caps + g_capN);
    std::sort(caps.begin(), caps.end(), [](const Cap& a, const Cap& b) { return a.count > b.count; });
    for (const auto& c : caps) cands.push_back({c.bs, "capturado"});
    ck("chooseSource: %zu candidatos (capturados=%d total=%u)", cands.size(), g_capN, g_capTotal);
    for (const auto& c : cands) {
        const bool risky = std::strcmp(c.origin, "capturado") != 0;
        if (risky) setMark("A");
        const bool ok = testSource(c.bs);
        if (risky) setMark("-");
        ck("  candidato %p (%s): %s", reinterpret_cast<void*>(c.bs), c.origin, ok ? "OK" : "falhou");
        if (!ok) continue;
        g_bs = c.bs;
        g_bsOrigin = c.origin;
        const BlockPos high{0, 32767, 0};
        g_air = getBlockFn()(reinterpret_cast<void*>(g_bs), &high);
        std::int16_t mn = 0, mx = 0;
        safeRead(g_bs + kBsMinH, &mn, 2);
        safeRead(g_bs + kBsMaxH, &mx, 2);
        g_minY = (mn >= -512 && mn <= 16) ? mn : -64;
        g_maxH = (mx >= 64 && mx <= 1024) ? mx : 320;
        ck("BlockSource escolhido %p (%s) minY=%d maxH=%d (lidos %d/%d)", reinterpret_cast<void*>(g_bs), c.origin, g_minY, g_maxH, mn, mx);
        return;
    }
}

std::uint64_t subKey(int cx, int cz, int sy) {
    return (static_cast<std::uint64_t>(cx + 0x800000) << 32) | (static_cast<std::uint64_t>(cz + 0x800000) << 8) | static_cast<std::uint64_t>(sy);
}

void rebuildSnapshot() {
    auto all = std::make_shared<std::vector<Hit>>();
    for (const auto& kv : g_results) all->insert(all->end(), kv.second.begin(), kv.second.end());
    g_snapCount.store(static_cast<int>(all->size()));
    std::lock_guard<std::mutex> lock(g_snapMutex);
    g_snap = std::move(all);
    g_snapDirty = false;
    g_lastSnapMs = nowMs();
}

void clearResults() {
    g_results.clear();
    g_scan = ScanState{};
    rebuildSnapshot();
}

bool chunkLooksLoaded(int cx, int cz) {
    static const int ys[] = {2, 0, 32, 64, 96};
    const int bx[2] = {cx * 16 + 4, cx * 16 + 11}, bz[2] = {cz * 16 + 4, cz * 16 + 11};
    for (int yi = 0; yi < 5; ++yi) {
        const int y = yi == 0 ? g_minY + 2 : ys[yi];
        for (int i = 0; i < 2; ++i) {
            const BlockPos p{bx[i], y, bz[i]};
            const void* b = getBlockFn()(reinterpret_cast<void*>(g_bs), &p);
            if (plausibleBlockPtr(b) && b != g_air) return true;
        }
    }
    return false;
}

void rebuildOrder(int cx, int cz, int radiusChunks, int nSub) {
    g_scan.centerCx = cx;
    g_scan.centerCz = cz;
    g_scan.radiusChunks = radiusChunks;
    g_scan.nSub = nSub;
    g_scan.order.clear();
    for (int dx = -radiusChunks; dx <= radiusChunks; ++dx)
        for (int dz = -radiusChunks; dz <= radiusChunks; ++dz)
            if (dx * dx + dz * dz <= radiusChunks * radiusChunks + 1) g_scan.order.emplace_back(dx, dz);
    std::sort(g_scan.order.begin(), g_scan.order.end(), [](const auto& a, const auto& b) {
        return a.first * a.first + a.second * a.second < b.first * b.first + b.second * b.second;
    });
    g_scan.ci = 0;
    g_scan.sy = 0;
    g_scan.li = 0;
    g_scan.chunkChecked = false;
    g_scan.passDone = false;
    g_scan.cur.clear();
    // descarta resultados longe demais
    for (auto it = g_results.begin(); it != g_results.end();) {
        const int rcx = static_cast<int>(it->first >> 32) - 0x800000;
        const int rcz = static_cast<int>((it->first >> 8) & 0xFFFFFF) - 0x800000;
        if (std::abs(rcx - cx) > radiusChunks + 2 || std::abs(rcz - cz) > radiusChunks + 2) it = g_results.erase(it);
        else ++it;
    }
    g_snapDirty = true;
}

void scanSlice(double budgetMs) {
    if (!g_bs || !g_orig[kG] || !g_haveCam || g_nameBroken || g_scanCrash >= 2) return;
    const double t0 = nowMs();
    const int radius = g_cfgRadius.load();
    const int radiusChunks = std::clamp((radius + 15) / 16, 1, 12);
    const int ymax = std::min(g_cfgYMax.load(), g_maxH - 1);
    const int nSub = std::max(1, (ymax - g_minY + 16) / 16);
    const int cx = static_cast<int>(std::floor(g_cam[0] / 16.0f)), cz = static_cast<int>(std::floor(g_cam[2] / 16.0f));
    if (cx != g_scan.centerCx || cz != g_scan.centerCz || radiusChunks != g_scan.radiusChunks || nSub != g_scan.nSub)
        rebuildOrder(cx, cz, radiusChunks, nSub);
    if (g_scan.passDone) {
        if (t0 < g_scan.nextPassAt) {
            if (g_snapDirty && t0 - g_lastSnapMs > 100) rebuildSnapshot();
            return;
        }
        g_scan.ci = 0;
        g_scan.sy = 0;
        g_scan.li = 0;
        g_scan.chunkChecked = false;
        g_scan.passDone = false;
    }
    setMark("S");
    std::uint64_t calls = 0;
    bool outOfTime = false;
    const void* lastBlk = nullptr;
    std::uint16_t lastCls = 0;
    while (!outOfTime) {
        if (g_scan.ci >= g_scan.order.size()) {
            g_scan.passDone = true;
            g_scan.nextPassAt = nowMs() + 1000.0;
            ++g_scan.passes;
            g_snapDirty = true;
            // Mundo com poucos tipos de bloco (ex.: superplano) nunca junta 24 amostras:
            // calibra com o que tiver ao fim de uma passada completa.
            if (!g_nameCalibrated && !g_nameBroken && g_samples.size() >= 3 && g_nameValid.load() < 8) calibrateName();
            break;
        }
        const int ccx = g_scan.centerCx + g_scan.order[g_scan.ci].first;
        const int ccz = g_scan.centerCz + g_scan.order[g_scan.ci].second;
        if (!g_scan.chunkChecked) {
            g_scan.chunkLoaded = chunkLooksLoaded(ccx, ccz);
            g_scan.chunkChecked = true;
            calls += 10;
            if (!g_scan.chunkLoaded) {
                for (int sy = 0; sy < g_scan.nSub; ++sy) g_results.erase(subKey(ccx, ccz, sy));
                g_snapDirty = true;
                ++g_scan.ci;
                g_scan.chunkChecked = false;
                g_scan.sy = 0;
                g_scan.li = 0;
                continue;
            }
        }
        const int baseY = g_minY + g_scan.sy * 16;
        for (; g_scan.li < 4096; ++g_scan.li) {
            const int li = g_scan.li;
            const BlockPos p{ccx * 16 + (li & 15), baseY + (li >> 8), ccz * 16 + ((li >> 4) & 15)};
            const void* b = getBlockFn()(reinterpret_cast<void*>(g_bs), &p);
            ++calls;
            if (b != g_air && plausibleBlockPtr(b)) {
                std::uint16_t cls;
                if (b == lastBlk) cls = lastCls;
                else {
                    cls = classifyBlock(b);
                    lastBlk = b;
                    lastCls = cls;
                }
                if (cls & 0xFF) g_scan.cur.push_back({p.x, p.y, p.z, static_cast<std::uint8_t>(cls & 0xFF), static_cast<std::uint8_t>(cls >> 8)});
            }
            if ((li & 255) == 255 && nowMs() - t0 > budgetMs) {
                ++g_scan.li;
                outOfTime = true;
                break;
            }
        }
        if (g_scan.li >= 4096) {
            g_results[subKey(ccx, ccz, g_scan.sy)] = std::move(g_scan.cur);
            g_scan.cur.clear();
            g_snapDirty = true;
            g_scan.li = 0;
            ++g_scan.sy;
            if (g_scan.sy >= g_scan.nSub) {
                g_scan.sy = 0;
                ++g_scan.ci;
                g_scan.chunkChecked = false;
            }
        }
    }
    setMark("-");
    g_scanCalls.fetch_add(calls);
    g_scanMsX100.store(static_cast<int>((nowMs() - t0) * 100.0));
    if (g_snapDirty && nowMs() - g_lastSnapMs > 150) rebuildSnapshot();
}

// ---------------------------------------------------------------- scanner rapido (paleta dos subchunks)
// Em vez de chamar getBlock pra cada bloco, le a paleta de cada subchunk carregado: se nenhum bloco da
// paleta e storage, o subchunk inteiro e pulado; se tiver, decodifica os indices e acha a posicao exata.
// Assinaturas e offsets (26.70) tirados do BedrockTools (QYCottage/BedrockTools, licenca MIT).
constexpr const char* kFastSigs[] = {
    "? ? ? D1 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 56 D0 3B D5 F3 03 00 AA ? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9 1F 01 09 EB",  // BlockSourceGetChunk
    "? ? ? ? ? ? ? 91 F5 03 00 AA 08 7C 00 A9 F7 03 00 AA 00 60 00 91 ? ? ? F8 ? ? ? ? ? ? ? 91 ? ? ? ? ? ? ? C8 ? ? ? B5 ? ? ? 91 ? ? ? 52 ? ? ? F9 ? ? ? ? ? ? ? 91 ? ? ? ? ? ? ? F9 ? ? ? F9 ? ? ? F9 ? ? ? F9 ? ? ? ? ? ? ? 91 E1 03 00 91 ? ? ? ?",  // SubChunkStorageType0
    "E0 03 1F AA E1 03 1F AA C0 03 5F D6 E0 03 1F AA C0 03 5F D6 ? ? ? F9 ? ? ? 91 C0 03 5F D6 ? ? ? A9 ? ? ? F9",  // SubChunkStorageWords0
    "01 08 40 F9 00 20 00 91 C0 03 5F D6 ? ? ? A9 ? ? ? F9 FD 03 00 91 ? ? ? ? ? ? ? 91",  // SubChunkStoragePalette0
    "? ? ? ? ? ? ? 91 F3 03 00 AA 08 00 00 F9 01 60 08 91 E0 03 1F AA ? ? ? ? ? ? ? 91 ? ? ? F9 ? ? ? A8 ? ? ? ? ? ? ? A9 ? ? ? F9 FD 03 00 91 ? ? ? ? ? ? ? 91 F3 03 00 AA ? ? ? F9 ? ? ? 91 E0 03 1F AA ? ? ? ? ? ? ? 91 ? ? ? ? E0 03 13 AA ? ? ? F9 ? ? ? A8 ? ? ? ? ? ? ? F9 ? ? ? B4 ? ? ? D1 ? ? ? 6D ? ? ? 6D",  // SubChunkStorageType1
    "00 20 00 91 01 10 80 52 C0 03 5F D6 20 00 80 52 C0 03 5F D6 ? ? ? F9 ? ? ? 91 C0 03 5F D6 ? ? ? D1 ? ? ? A9",  // SubChunkStorageWords1
    "01 0C 41 F9 00 20 08 91 C0 03 5F D6 ? ? ? D1 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9",  // SubChunkStoragePalette1
    "? ? ? ? ? ? ? 91 F7 03 00 AA F4 03 00 AA E8 86 00 F8 13 20 10 91 E0 03 17 AA E1 03 1F 2A",  // SubChunkStorageType2
    "00 20 00 91 01 20 80 52 C0 03 5F D6 40 00 80 52 C0 03 5F D6 ? ? ? F9 ? ? ? 91 C0 03 5F D6 ? ? ? A9 ? ? ? F9",  // SubChunkStorageWords2
    "01 14 42 F9 00 20 10 91 C0 03 5F D6 ? ? ? A9 ? ? ? F9 FD 03 00 91 ? ? ? ? ? ? ? 91",  // SubChunkStoragePalette2
    "? ? ? ? ? ? ? 91 F7 03 00 AA F4 03 00 AA E8 86 00 F8 18 C0 19 91 E0 03 17 AA E1 03 1F 2A",  // SubChunkStorageType3
    "00 20 00 91 41 33 80 52 C0 03 5F D6 60 00 80 52 C0 03 5F D6 ? ? ? F9 ? ? ? 91 C0 03 5F D6 ? ? ? A9 ? ? ? F9",  // SubChunkStorageWords3
    "01 58 43 F9 00 C0 19 91 C0 03 5F D6 ? ? ? A9 ? ? ? F9 FD 03 00 91 ? ? ? ? ? ? ? 91",  // SubChunkStoragePalette3
    "? ? ? ? ? ? ? 91 F7 03 00 AA F4 03 00 AA E8 86 00 F8 13 20 20 91 E0 03 17 AA E1 03 1F 2A",  // SubChunkStorageType4
    "00 20 00 91 01 40 80 52 C0 03 5F D6 80 00 80 52 C0 03 5F D6 ? ? ? F9 ? ? ? 91 C0 03 5F D6 ? ? ? A9 ? ? ? F9",  // SubChunkStorageWords4
    "01 44 44 F9 00 20 20 91 C0 03 5F D6 ? ? ? A9 ? ? ? F9 FD 03 00 91 ? ? ? ? ? ? ? 91",  // SubChunkStoragePalette4
    "? ? ? ? ? ? ? 91 17 20 00 91 F4 03 00 AA 08 00 00 F9 E0 03 17 AA E1 03 1F 2A ? ? ? 52 ? ? ? ? 00 E4 00 6F ? ? ? 91 ? ? ? 91 ? ? ? F9 ? ? ? AD ? ? ? AD ? ? ? AD ? ? ? AD ? ? ? AD ? ? ? AD ? ? ? AD ? ? ? AD ? ? ? ? 5F 03 16 EB ? ? ? 54 ? ? ? F9 ? ? ? B4",  // SubChunkStorageType5
    "00 20 00 91 61 55 80 52 C0 03 5F D6 A0 00 80 52 C0 03 5F D6 ? ? ? F9 ? ? ? 91 C0 03 5F D6 ? ? ? A9 ? ? ? F9",  // SubChunkStorageWords5
    "01 DC 45 F9 00 E0 2A 91 C0 03 5F D6 ? ? ? A9 ? ? ? F9 FD 03 00 91 ? ? ? ? ? ? ? 91",  // SubChunkStoragePalette5
    "? ? ? ? ? ? ? 91 F7 03 00 AA F4 03 00 AA E8 86 00 F8 18 60 33 91 E0 03 17 AA E1 03 1F 2A",  // SubChunkStorageType6
    "00 20 00 91 81 66 80 52 C0 03 5F D6 C0 00 80 52 C0 03 5F D6 ? ? ? F9 ? ? ? 91 C0 03 5F D6 ? ? ? A9 ? ? ? F9",  // SubChunkStorageWords6
    "01 6C 47 F9 00 60 33 91 C0 03 5F D6 ? ? ? A9 ? ? ? F9 FD 03 00 91 ? ? ? ? ? ? ? 91",  // SubChunkStoragePalette6
    "? ? ? ? ? ? ? 91 F7 03 00 AA 09 01 82 52 F4 03 00 AA E1 03 1F 2A ? ? ? F8 18 00 09 8B",  // SubChunkStorageType8
    "00 20 00 91 01 80 80 52 C0 03 5F D6 00 01 80 52 C0 03 5F D6 ? ? ? F9 ? ? ? 52 00 00 08 8B C0 03 5F D6 ? ? ? A9 ? ? ? F9 FD 03 00 91",  // SubChunkStorageWords8
    "01 04 4C F9 08 01 82 52 00 00 08 8B C0 03 5F D6 ? ? ? A9 ? ? ? F9 FD 03 00 91 ? ? ? ?",  // SubChunkStoragePalette8
    "? ? ? ? ? ? ? 91 F7 03 00 AA 09 01 84 52 F4 03 00 AA E1 03 1F 2A ? ? ? F8 1B 00 09 8B",  // SubChunkStorageType16
    "00 20 00 91 01 00 81 52 C0 03 5F D6 00 02 80 52 C0 03 5F D6 ? ? ? 52 ? ? ? F8 ? ? ? 52 00 00 08 8B C0 03 5F D6 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9",  // SubChunkStorageWords16
    "08 01 94 52 01 68 68 F8 08 01 84 52 00 00 08 8B C0 03 5F D6 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9",  // SubChunkStoragePalette16
};
constexpr int kFastSigCount = sizeof(kFastSigs) / sizeof(kFastSigs[0]);
constexpr int kShapeBits[9] = {0, 1, 2, 3, 4, 5, 6, 8, 16};
constexpr std::size_t kLcMin = 0x38, kLcSubChunks = 0x1C8, kSubChunkSize = 0x68, kSubChunkBlocks = 0x30;

struct ChunkPos { int x, z; };
struct SpanRet { const void* data; std::size_t size; };
using GetChunkFn = void* (*)(void*, const ChunkPos*);
using SpanFn = SpanRet (*)(const void*);
struct Shape { std::uintptr_t type; SpanFn words, palette; int bits; };

std::uintptr_t g_fastAddr[kFastSigCount]{};
Shape g_shapes[9]{};
GetChunkFn g_getChunk = nullptr;
std::atomic<int> g_fastState{0};  // 0 = procurando, 1 = pronto, -1 = indisponivel
bool g_fastBroken = false;
int g_fastChecked = 0;
std::atomic<int> g_fastUnknown{0};

std::uintptr_t adrpAdd(std::uintptr_t address) {
    std::uint32_t ins[2];
    std::memcpy(ins, reinterpret_cast<const void*>(address), sizeof(ins));
    const std::uint32_t page = ins[0], add = ins[1], reg = page & 31u;
    if ((page & 0x9f000000u) != 0x90000000u || (add & 0xffc00000u) != 0x91000000u || ((add >> 5) & 31u) != reg || (add & 31u) != reg)
        return 0;
    const auto imm = static_cast<std::int64_t>(((page >> 29) & 3u) | ((page >> 3) & 0x1ffffcu));
    const auto off = (imm >= 0x100000 ? imm - 0x200000 : imm) * 4096;
    return static_cast<std::uintptr_t>(static_cast<std::intptr_t>(address & ~std::uintptr_t{4095}) + off + ((add >> 10) & 4095u));
}

struct Pattern { std::vector<std::uint8_t> bytes, mask; };
Pattern parsePattern(const char* text) {
    Pattern p;
    const char* c = text;
    while (*c) {
        while (*c == ' ') ++c;
        if (!*c) break;
        if (*c == '?') {
            p.bytes.push_back(0);
            p.mask.push_back(0);
            ++c;
            if (*c == '?') ++c;
        } else {
            p.bytes.push_back(static_cast<std::uint8_t>(std::strtoul(c, nullptr, 16)));
            p.mask.push_back(1);
            c += 2;
        }
    }
    return p;
}

void fastSigThread() {
    const double t0 = nowMs();
    struct Seg { std::uintptr_t b, e; };
    std::vector<Seg> segs;
    dl_iterate_phdr(
        [](dl_phdr_info* info, std::size_t, void* data) -> int {
            if (!info->dlpi_name || !std::strstr(info->dlpi_name, "libminecraftpe.so")) return 0;
            auto* out = static_cast<std::vector<Seg>*>(data);
            for (int i = 0; i < info->dlpi_phnum; ++i) {
                const auto& ph = info->dlpi_phdr[i];
                if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X) && (ph.p_flags & PF_R))
                    out->push_back({info->dlpi_addr + ph.p_vaddr, info->dlpi_addr + ph.p_vaddr + ph.p_memsz});
            }
            return 1;
        },
        &segs);
    std::vector<Pattern> pats;
    std::unordered_map<std::uint32_t, std::vector<std::pair<int, int>>> anchors;  // palavra -> (padrao, offset)
    static const std::uint32_t common[] = {0xd65f03c0u, 0x910003fdu, 0xaa1f03e0u, 0xaa1f03e1u, 0xaa0003f3u};
    for (int i = 0; i < kFastSigCount; ++i) {
        pats.push_back(parsePattern(kFastSigs[i]));
        const Pattern& p = pats.back();
        int best = -1;
        for (int off = 0; off + 4 <= static_cast<int>(p.bytes.size()); off += 4) {
            if (!(p.mask[off] && p.mask[off + 1] && p.mask[off + 2] && p.mask[off + 3])) continue;
            std::uint32_t w;
            std::memcpy(&w, &p.bytes[off], 4);
            bool isCommon = false;
            for (std::uint32_t c : common) isCommon |= c == w;
            if (best < 0 || !isCommon) best = off;
            if (!isCommon) break;
        }
        if (best < 0) continue;
        std::uint32_t w;
        std::memcpy(&w, &pats.back().bytes[best], 4);
        anchors[w].push_back({i, best});
    }
    int found = 0;
    for (const Seg& sg : segs) {
        for (std::uintptr_t a = (sg.b + 3) & ~std::uintptr_t{3}; a + 4 <= sg.e && found < kFastSigCount; a += 4) {
            const std::uint32_t w = *reinterpret_cast<const std::uint32_t*>(a);
            auto it = anchors.find(w);
            if (it == anchors.end()) continue;
            for (const auto& [pi, off] : it->second) {
                if (g_fastAddr[pi]) continue;
                const std::uintptr_t start = a - off;
                const Pattern& p = pats[pi];
                if (start < sg.b || start + p.bytes.size() > sg.e) continue;
                const auto* m = reinterpret_cast<const std::uint8_t*>(start);
                bool ok = true;
                for (std::size_t k = 0; k < p.bytes.size() && ok; ++k) ok = !p.mask[k] || m[k] == p.bytes[k];
                if (ok) {
                    g_fastAddr[pi] = start;
                    ++found;
                }
            }
        }
    }
    bool ok = g_fastAddr[0] != 0;
    g_getChunk = reinterpret_cast<GetChunkFn>(g_fastAddr[0]);
    for (int s = 0; s < 9; ++s) {
        const std::uintptr_t t = g_fastAddr[1 + s * 3], w = g_fastAddr[2 + s * 3], pl = g_fastAddr[3 + s * 3];
        g_shapes[s] = {t ? adrpAdd(t) : 0, reinterpret_cast<SpanFn>(w), reinterpret_cast<SpanFn>(pl), kShapeBits[s]};
        if (!g_shapes[s].type || !w || !pl) ok = false;
    }
    ck("scanner rapido: assinaturas %d/%d em %.0fms -> %s", found, kFastSigCount, nowMs() - t0, ok ? "ok" : "FALTANDO (usa o scan antigo)");
    if (!ok)
        for (int i = 0; i < kFastSigCount; ++i)
            if (!g_fastAddr[i]) ck("  faltou assinatura %d", i);
    g_fastState.store(ok ? 1 : -1);
}

bool fastActive() { return g_fastState.load() == 1 && !g_fastBroken; }

struct FastState {
    std::vector<std::pair<int, int>> order;
    std::size_t ci = 0;
    int cx = 0, cz = 0, radiusChunks = 0;
    bool running = false;
    double nextAt = 0;
    std::uint64_t passes = 0;
    int loaded = 0;
} g_fast;

// Varre um chunk inteiro pela paleta. Retorna false se a estrutura nao bate (offsets errados).
bool fastScanChunk(int cx, int cz, std::vector<Hit>& out, bool& isLoaded) {
    isLoaded = false;
    const ChunkPos pos{cx, cz};
    void* chunk = g_getChunk(reinterpret_cast<void*>(g_bs), &pos);
    if (!chunk) return true;
    const std::uint64_t c = reinterpret_cast<std::uint64_t>(chunk);
    int minPos[3]{};
    std::uint64_t vec[2]{};
    if (!plausible(c) || !safeRead(c + kLcMin, minPos, sizeof(minPos)) || !safeRead(c + kLcSubChunks, vec, sizeof(vec))) return false;
    if (minPos[0] != cx * 16 || minPos[2] != cz * 16) return false;
    if (vec[0] == 0 || vec[1] < vec[0]) return true;
    const std::uint64_t bytes = vec[1] - vec[0];
    if (bytes % kSubChunkSize || bytes / kSubChunkSize > 256) return false;
    isLoaded = true;
    const int nSub = static_cast<int>(bytes / kSubChunkSize);
    for (int s = 0; s < nSub; ++s) {
        std::uint64_t storage = 0;
        if (!readQword(vec[0] + s * kSubChunkSize + kSubChunkBlocks, storage) || !plausible(storage)) continue;
        std::uint64_t type = 0;
        if (!readQword(storage, type)) continue;
        const Shape* shape = nullptr;
        for (const Shape& sh : g_shapes)
            if (sh.type == type) shape = &sh;
        if (!shape) {
            g_fastUnknown.fetch_add(1);
            continue;
        }
        const SpanRet pal = shape->palette(reinterpret_cast<const void*>(storage));
        if (!pal.data || pal.size == 0 || pal.size > 4096) continue;
        const auto* palette = static_cast<const void* const*>(pal.data);
        std::uint16_t cls[4096];
        bool any = false;
        for (std::size_t i = 0; i < pal.size; ++i) {
            const void* b = palette[i];
            cls[i] = (b && b != g_air && plausibleBlockPtr(b)) ? classifyBlock(b) : 0;
            any |= (cls[i] & 0xFF) != 0;
        }
        if (!any) continue;
        const int baseY = minPos[1] + s * 16;
        if (shape->bits == 0) {
            for (int li = 0; li < 4096; ++li)
                out.push_back({cx * 16 + (li >> 8), baseY + (li & 15), cz * 16 + ((li >> 4) & 15), static_cast<std::uint8_t>(cls[0] & 0xFF),
                               static_cast<std::uint8_t>(cls[0] >> 8)});
            continue;
        }
        const SpanRet words = shape->words(reinterpret_cast<const void*>(storage));
        if (!words.data) continue;
        const auto* w = static_cast<const std::uint32_t*>(words.data);
        const int bits = shape->bits, perWord = 32 / bits;
        const std::uint32_t mask = bits >= 32 ? 0xFFFFFFFFu : ((1u << bits) - 1u);
        if (words.size < static_cast<std::size_t>((4096 + perWord - 1) / perWord)) continue;
        for (int li = 0; li < 4096; ++li) {
            const std::uint32_t idx = (w[li / perWord] >> ((li % perWord) * bits)) & mask;
            if (idx >= pal.size || !(cls[idx] & 0xFF)) continue;
            // ordem do subchunk no Bedrock: x<<8 | z<<4 | y
            out.push_back({cx * 16 + (li >> 8), baseY + (li & 15), cz * 16 + ((li >> 4) & 15), static_cast<std::uint8_t>(cls[idx] & 0xFF),
                           static_cast<std::uint8_t>(cls[idx] >> 8)});
        }
    }
    return true;
}

void fastSlice(double budgetMs) {
    if (!g_bs || !g_haveCam || g_nameBroken || g_scanCrash >= 2 || !g_getChunk) return;
    const double t0 = nowMs();
    if (!g_fast.running) {
        if (t0 < g_fast.nextAt) {
            if (g_snapDirty && t0 - g_lastSnapMs > 50) rebuildSnapshot();
            return;
        }
        g_fast.cx = static_cast<int>(std::floor(g_cam[0] / 16.0f));
        g_fast.cz = static_cast<int>(std::floor(g_cam[2] / 16.0f));
        const int rc = std::clamp((g_cfgRadius.load() + 15) / 16, 1, 128);
        if (rc != g_fast.radiusChunks || g_fast.order.empty()) {
            g_fast.radiusChunks = rc;
            g_fast.order.clear();
            for (int dx = -rc; dx <= rc; ++dx)
                for (int dz = -rc; dz <= rc; ++dz)
                    if (dx * dx + dz * dz <= rc * rc + 1) g_fast.order.emplace_back(dx, dz);
            std::sort(g_fast.order.begin(), g_fast.order.end(), [](const auto& a, const auto& b) {
                return a.first * a.first + a.second * a.second < b.first * b.first + b.second * b.second;
            });
        }
        for (auto it = g_results.begin(); it != g_results.end();) {
            const int rcx = static_cast<int>(it->first >> 32) - 0x800000;
            const int rcz = static_cast<int>((it->first >> 8) & 0xFFFFFF) - 0x800000;
            if (std::abs(rcx - g_fast.cx) > rc + 1 || std::abs(rcz - g_fast.cz) > rc + 1) {
                it = g_results.erase(it);
                g_snapDirty = true;
            } else {
                ++it;
            }
        }
        g_fast.ci = 0;
        g_fast.loaded = 0;
        g_fast.running = true;
    }
    setMark("S");
    std::vector<Hit> hits;
    while (g_fast.ci < g_fast.order.size()) {
        const int ccx = g_fast.cx + g_fast.order[g_fast.ci].first;
        const int ccz = g_fast.cz + g_fast.order[g_fast.ci].second;
        ++g_fast.ci;
        hits.clear();
        bool isLoaded = false;
        if (!fastScanChunk(ccx, ccz, hits, isLoaded)) {
            if (++g_fastChecked > 0 && g_fast.loaded == 0 && g_fast.passes == 0) {
                ck("scanner rapido: estrutura do chunk nao bate em (%d,%d) -> volta pro scan antigo", ccx, ccz);
                g_fastBroken = true;
                setMark("-");
                return;
            }
            continue;
        }
        const std::uint64_t key = subKey(ccx, ccz, 0);
        if (!isLoaded) {
            if (g_results.erase(key)) g_snapDirty = true;
        } else {
            ++g_fast.loaded;
            auto it = g_results.find(key);
            const bool changed = it == g_results.end() || it->second.size() != hits.size() ||
                                 !std::equal(hits.begin(), hits.end(), it->second.begin(), [](const Hit& a, const Hit& b) {
                                     return a.x == b.x && a.y == b.y && a.z == b.z && a.kind == b.kind && a.color == b.color;
                                 });
            if (changed) {
                if (hits.empty()) g_results.erase(key);
                else g_results[key] = hits;
                g_snapDirty = true;
            }
        }
        if ((g_fast.ci & 7) == 0 && nowMs() - t0 > budgetMs) break;
    }
    if (g_fast.ci >= g_fast.order.size()) {
        g_fast.running = false;
        g_fast.nextAt = nowMs() + 250.0;
        ++g_fast.passes;
        // o scanner rapido tambem precisa disparar a calibracao do nome (antes so o scan antigo fazia)
        if (!g_nameCalibrated && !g_nameBroken && g_samples.size() >= 3 && g_nameValid.load() < 8) calibrateName();
    }
    setMark("-");
    if (g_snapDirty && nowMs() - g_lastSnapMs > 50) rebuildSnapshot();
}

// ---------------------------------------------------------------- atualizacao rapida
// Revalida os storages ja achados (some quase na hora quando o bloco e quebrado).
double g_lastRecheckMs = 0;
void recheckHits() {
    if (!g_bs || !g_orig[kG] || g_nameBroken || g_scanCrash >= 2) return;
    const double now = nowMs();
    if (now - g_lastRecheckMs < 150.0) return;
    g_lastRecheckMs = now;
    setMark("S");
    std::uint64_t calls = 0;
    for (auto& kv : g_results) {
        auto& hits = kv.second;
        for (auto it = hits.begin(); it != hits.end();) {
            const BlockPos p{it->x, it->y, it->z};
            const void* b = getBlockFn()(reinterpret_cast<void*>(g_bs), &p);
            ++calls;
            std::uint16_t cls = 0;
            if (b != g_air && plausibleBlockPtr(b)) cls = classifyBlock(b);
            if ((cls & 0xFF) != it->kind) {
                it = hits.erase(it);
                g_snapDirty = true;
            } else {
                ++it;
            }
        }
    }
    setMark("-");
    g_scanCalls.fetch_add(calls);
}

// Varre so os chunks em volta do jogador (3x3, 3 subchunks na altura dele) a cada ~0.5s,
// pra storage colocado perto aparecer rapido sem esperar a passada completa.
struct NearState {
    int cx = 0, cz = 0, sy0 = 0;
    int i = 0, li = 0;  // i: 0..26 (chunk 3x3 x 3 subchunks)
    bool running = false;
    double nextAt = 0;
    std::vector<Hit> cur;
} g_near;

void nearSlice(double budgetMs) {
    if (!g_bs || !g_orig[kG] || !g_haveCam || g_nameBroken || g_scanCrash >= 2) return;
    const double t0 = nowMs();
    if (!g_near.running) {
        if (t0 < g_near.nextAt) return;
        g_near.cx = static_cast<int>(std::floor(g_cam[0] / 16.0f));
        g_near.cz = static_cast<int>(std::floor(g_cam[2] / 16.0f));
        g_near.sy0 = static_cast<int>(std::floor((g_cam[1] - static_cast<float>(g_minY)) / 16.0f)) - 1;
        g_near.i = 0;
        g_near.li = 0;
        g_near.cur.clear();
        g_near.running = true;
    }
    const int ymax = std::min(g_cfgYMax.load(), g_maxH - 1);
    const int nSub = std::max(1, (ymax - g_minY + 16) / 16);
    setMark("S");
    std::uint64_t calls = 0;
    const void* lastBlk = nullptr;
    std::uint16_t lastCls = 0;
    while (g_near.i < 27) {
        const int ccx = g_near.cx + (g_near.i % 3) - 1;
        const int ccz = g_near.cz + ((g_near.i / 3) % 3) - 1;
        const int sy = g_near.sy0 + g_near.i / 9;
        if (sy < 0 || sy >= nSub) {
            ++g_near.i;
            g_near.li = 0;
            continue;
        }
        const int baseY = g_minY + sy * 16;
        bool outOfTime = false;
        for (; g_near.li < 4096; ++g_near.li) {
            const int li = g_near.li;
            const BlockPos p{ccx * 16 + (li & 15), baseY + (li >> 8), ccz * 16 + ((li >> 4) & 15)};
            const void* b = getBlockFn()(reinterpret_cast<void*>(g_bs), &p);
            ++calls;
            if (b != g_air && plausibleBlockPtr(b)) {
                std::uint16_t cls;
                if (b == lastBlk) cls = lastCls;
                else {
                    cls = classifyBlock(b);
                    lastBlk = b;
                    lastCls = cls;
                }
                if (cls & 0xFF) g_near.cur.push_back({p.x, p.y, p.z, static_cast<std::uint8_t>(cls & 0xFF), static_cast<std::uint8_t>(cls >> 8)});
            }
            if ((li & 255) == 255 && nowMs() - t0 > budgetMs) {
                ++g_near.li;
                outOfTime = true;
                break;
            }
        }
        if (g_near.li >= 4096) {
            g_results[subKey(ccx, ccz, sy)] = std::move(g_near.cur);
            g_near.cur.clear();
            g_snapDirty = true;
            g_near.li = 0;
            ++g_near.i;
        }
        if (outOfTime) break;
    }
    if (g_near.i >= 27) {
        g_near.running = false;
        g_near.nextAt = nowMs() + 500.0;
    }
    setMark("-");
    g_scanCalls.fetch_add(calls);
    if (g_snapDirty && nowMs() - g_lastSnapMs > 50) rebuildSnapshot();
}

// ---------------------------------------------------------------- frame
void resetWorld(const char* why) {
    ck("reset do mundo: %s", why);
    g_bs = 0;
    g_air = nullptr;
    g_fillOk = false;
    g_matTried = false;
    g_worldFrames = 0;
    g_capN = 0;
    g_capTotal = 0;
    g_capOn = true;
    g_player = 0;
    g_worldSc = g_worldTess = 0;
    g_haveDir = false;
    g_near = NearState{};
    g_fast = FastState{};
    clearResults();
}

bool readRotation(std::uint64_t player, float& pitch, float& yaw) {
    std::uint64_t rc = 0;
    if (!plausible(player) || !readQword(player + kActorRotComp, rc) || !plausible(rc)) return false;
    float r[2]{};
    if (!safeRead(rc, r, sizeof(r))) return false;
    if (!std::isfinite(r[0]) || !std::isfinite(r[1]) || std::fabs(r[0]) > 91.0f) return false;
    pitch = r[0];
    yaw = r[1];
    return true;
}

void onFrame(std::uint64_t playerArg) {
    const double now = nowMs();
    if (g_lastFrameMs > 0 && now - g_lastFrameMs > 2000.0) resetWorld("pausa de frames (mundo novo ou menu)");
    g_lastFrameMs = now;
    ++g_worldFrames;
    if (g_lrp != g_lrpSeen) {
        if (g_lrpSeen) resetWorld("novo LevelRendererPlayer");
        g_lrpSeen = g_lrp;
    }
    float cam[3]{};
    g_haveCam = g_lrp && safeRead(g_lrp + kLrpCam, cam, sizeof(cam)) && std::isfinite(cam[0]) && std::isfinite(cam[1]) &&
                std::isfinite(cam[2]);
    if (g_haveCam) std::memcpy(g_cam, cam, sizeof(cam));
    float pitch = 0, yaw = 0;
    if (plausible(playerArg)) {
        if (g_player != playerArg) ck("jogador(U.x2)=%p", reinterpret_cast<void*>(playerArg));
        g_player = playerArg;
    }
    if (readRotation(playerArg, pitch, yaw)) {
        g_pitch = pitch;
        g_yaw = yaw;
        if (!g_haveDir) ck("rotacao ok (pitch %.1f yaw %.1f)", pitch, yaw);
        g_haveDir = true;
    } else {
        if (g_haveDir) ck("rotacao ilegivel");
        g_haveDir = false;
    }
    if (!g_cfgEnabled.load()) return;
    if (!g_matTried && g_worldFrames >= 240) resolveMaterials();
    if (g_capOn && (g_worldFrames >= 600 || g_capTotal >= 4000)) g_capOn = false;
    if (!g_bs && g_worldFrames >= 300 && g_haveCam && (!g_capOn || g_capTotal > 0 || g_worldFrames >= 450)) chooseSource();
    if (g_bs) {
        recheckHits();
        if (fastActive()) {
            fastSlice(2.0);
        } else if (g_fastState.load() != 0) {
            nearSlice(1.0);
            scanSlice(g_worldFrames < 2400 ? 3.0 : 1.5);
        }
    }
}

// ---------------------------------------------------------------- desenho
struct Seg {
    float a[3], b[3];
    std::uint8_t color;
    float alpha;
};
std::vector<Seg> g_segs;
std::vector<std::pair<float, Hit>> g_vis;

void addSilhouette(const Hit& h, const float cam[3], std::uint8_t color) {
    const float x0 = static_cast<float>(h.x), y0 = static_cast<float>(h.y), z0 = static_cast<float>(h.z);
    const float x1 = x0 + 1.0f, y1 = y0 + 1.0f, z1 = z0 + 1.0f;
    const bool xp = cam[0] > x1, xn = cam[0] < x0, yp = cam[1] > y1, yn = cam[1] < y0, zp = cam[2] > z1, zn = cam[2] < z0;
    auto push = [&](float ax, float ay, float az, float bx, float by, float bz) {
        g_segs.push_back({{ax, ay, az}, {bx, by, bz}, color, 1.0f});
    };
    // arestas paralelas a X (y,z fixos): faces vizinhas = Y e Z
    for (int yi = 0; yi < 2; ++yi)
        for (int zi = 0; zi < 2; ++zi) {
            const bool fy = yi ? yp : yn, fz = zi ? zp : zn;
            if (fy != fz) push(x0, yi ? y1 : y0, zi ? z1 : z0, x1, yi ? y1 : y0, zi ? z1 : z0);
        }
    // paralelas a Y (x,z fixos): faces X e Z
    for (int xi = 0; xi < 2; ++xi)
        for (int zi = 0; zi < 2; ++zi) {
            const bool fx = xi ? xp : xn, fz = zi ? zp : zn;
            if (fx != fz) push(xi ? x1 : x0, y0, zi ? z1 : z0, xi ? x1 : x0, y1, zi ? z1 : z0);
        }
    // paralelas a Z (x,y fixos): faces X e Y
    for (int xi = 0; xi < 2; ++xi)
        for (int yi = 0; yi < 2; ++yi) {
            const bool fx = xi ? xp : xn, fy = yi ? yp : yn;
            if (fx != fy) push(xi ? x1 : x0, yi ? y1 : y0, z0, xi ? x1 : x0, yi ? y1 : y0, z1);
        }
}

// Preenchimento (30% de opacidade) so das faces viradas pra camera, pra nao somar opacidade.
struct Tri {
    float v[3][3];
    std::uint8_t color;
};
std::vector<Tri> g_tris;
constexpr float kFillAlpha = 0.30f;

void addFill(const Hit& h, const float cam[3], std::uint8_t color) {
    const float x0 = static_cast<float>(h.x), y0 = static_cast<float>(h.y), z0 = static_cast<float>(h.z);
    const float x1 = x0 + 1.0f, y1 = y0 + 1.0f, z1 = z0 + 1.0f;
    auto quad = [&](const float a[3], const float b[3], const float c[3], const float d[3]) {
        Tri t1{{{a[0], a[1], a[2]}, {b[0], b[1], b[2]}, {c[0], c[1], c[2]}}, color};
        Tri t2{{{a[0], a[1], a[2]}, {c[0], c[1], c[2]}, {d[0], d[1], d[2]}}, color};
        g_tris.push_back(t1);
        g_tris.push_back(t2);
    };
    if (cam[0] > x1) { const float a[3]{x1, y0, z0}, b[3]{x1, y1, z0}, c[3]{x1, y1, z1}, d[3]{x1, y0, z1}; quad(a, b, c, d); }
    if (cam[0] < x0) { const float a[3]{x0, y0, z0}, b[3]{x0, y0, z1}, c[3]{x0, y1, z1}, d[3]{x0, y1, z0}; quad(a, b, c, d); }
    if (cam[1] > y1) { const float a[3]{x0, y1, z0}, b[3]{x0, y1, z1}, c[3]{x1, y1, z1}, d[3]{x1, y1, z0}; quad(a, b, c, d); }
    if (cam[1] < y0) { const float a[3]{x0, y0, z0}, b[3]{x1, y0, z0}, c[3]{x1, y0, z1}, d[3]{x0, y0, z1}; quad(a, b, c, d); }
    if (cam[2] > z1) { const float a[3]{x0, y0, z1}, b[3]{x1, y0, z1}, c[3]{x1, y1, z1}, d[3]{x0, y1, z1}; quad(a, b, c, d); }
    if (cam[2] < z0) { const float a[3]{x0, y0, z0}, b[3]{x0, y1, z0}, c[3]{x1, y1, z0}, d[3]{x1, y0, z0}; quad(a, b, c, d); }
}

// Espessura +1px: GPU so faz linha de 1px, entao cada segmento ganha copias deslocadas 1px na tela
// (direita, cima e diagonal). O deslocamento cresce com a profundidade pra ficar ~1px em qualquer distancia.
constexpr float kLinePxWorld = 0.0013f;  // tamanho de 1px a 1 bloco de profundidade (fov ~70, tela ~1080px de altura)

void thickenSegs() {
    if (!g_haveDir || g_segs.empty()) return;
    const float kDeg = 3.14159265f / 180.0f, yaw = g_yaw * kDeg, pitch = g_pitch * kDeg;
    const float fx = -std::sin(yaw) * std::cos(pitch), fy = -std::sin(pitch), fz = std::cos(yaw) * std::cos(pitch);
    const float rx = -std::cos(yaw), ry = 0.0f, rz = -std::sin(yaw);
    float ux = ry * fz - rz * fy, uy = rz * fx - rx * fz, uz = rx * fy - ry * fx;
    const float ul = std::sqrt(ux * ux + uy * uy + uz * uz);
    if (ul < 1e-4f) return;
    ux /= ul; uy /= ul; uz /= ul;
    static const float kStamp[3][2] = {{1.0f, 0.0f}, {0.0f, 1.0f}, {1.0f, 1.0f}};
    const std::size_t n = g_segs.size();
    g_segs.reserve(n * 4);
    for (std::size_t i = 0; i < n; ++i) {
        const Seg s = g_segs[i];
        float px[2];
        for (int e = 0; e < 2; ++e) {
            const float* p = e ? s.b : s.a;
            const float depth = (p[0] - g_cam[0]) * fx + (p[1] - g_cam[1]) * fy + (p[2] - g_cam[2]) * fz;
            px[e] = std::max(depth, 0.1f) * kLinePxWorld;
        }
        for (const auto& st : kStamp) {
            Seg c = s;
            for (int e = 0; e < 2; ++e) {
                float* p = e ? c.b : c.a;
                p[0] += (st[0] * rx + st[1] * ux) * px[e];
                p[1] += (st[0] * ry + st[1] * uy) * px[e];
                p[2] += (st[0] * rz + st[1] * uz) * px[e];
            }
            g_segs.push_back(c);
        }
    }
}

bool drawEsp() {
    if (!g_cfgEnabled.load() || g_drawCrash >= 2 || !g_fillOk || !g_haveCam) return true;
    std::shared_ptr<const std::vector<Hit>> snap;
    {
        std::lock_guard<std::mutex> lock(g_snapMutex);
        snap = g_snap;
    }
    if (!snap || snap->empty()) return true;
    if (!g_sc || !g_tess) return false;
    std::uint64_t tessCheck = 0;
    if (!readQword(g_sc + kScTess, tessCheck) || tessCheck != g_tess) return false;  // chamada de outro passe: tenta na proxima

    const float radius = static_cast<float>(g_cfgRadius.load());
    const float r2 = radius * radius;
    g_vis.clear();
    for (const Hit& h : *snap) {
        if (h.kind == K_NONE || h.kind >= K_COUNT || !g_cfgKind[h.kind].load(std::memory_order_relaxed)) continue;
        const float dx = h.x + 0.5f - g_cam[0], dy = h.y + 0.5f - g_cam[1], dz = h.z + 0.5f - g_cam[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 <= r2) g_vis.emplace_back(d2, h);
    }
    if (g_vis.empty()) {
        g_drawnLast.store(0);
        return true;
    }
    if (g_vis.size() > 2000) {
        std::partial_sort(g_vis.begin(), g_vis.begin() + 2000, g_vis.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        g_vis.resize(2000);
    }
    g_drawnLast.store(static_cast<int>(g_vis.size()));

    const bool tracer = g_cfgTracer.load() && g_drawCrash < 1 && g_haveDir;
    float fx = 0, fy = 0, fz = 1;
    if (tracer) {
        const float kDeg = 3.14159265f / 180.0f, yaw = g_yaw * kDeg, pitch = g_pitch * kDeg;
        fx = -std::sin(yaw) * std::cos(pitch);
        fy = -std::sin(pitch);
        fz = std::cos(yaw) * std::cos(pitch);
    }
    g_segs.clear();
    g_tris.clear();
    for (const auto& v : g_vis) {
        const Hit& h = v.second;
        std::uint8_t color = h.kind == K_BLOCKS ? h.color : static_cast<std::uint8_t>(h.kind - 1);
        if (color >= kPalCount) color = 0;
        addFill(h, g_cam, color);
        addSilhouette(h, g_cam, color);
        if (tracer) {
            const float ox = g_cam[0] + fx * 0.6f, oy = g_cam[1] + fy * 0.6f, oz = g_cam[2] + fz * 0.6f;
            float tx = h.x + 0.5f, ty = h.y + 0.5f, tz = h.z + 0.5f;
            const float dx = tx - g_cam[0], dy = ty - g_cam[1], dz = tz - g_cam[2];
            const float ahead = dx * fx + dy * fy + dz * fz;
            if (ahead < 0.7f) {
                // Alvo atras (ou do lado) da camera: a linha seria cortada pelo plano da tela.
                // Desenha ate a borda da tela, no plano a 0.6 na frente, apontando pro lado do alvo.
                float lx = dx - fx * ahead, ly = dy - fy * ahead, lz = dz - fz * ahead;
                float len = std::sqrt(lx * lx + ly * ly + lz * lz);
                if (len < 1e-3f) {  // exatamente atras: aponta pra baixo da tela
                    lx = fx * fy;
                    ly = -1.0f + fy * fy;
                    lz = fz * fy;
                    len = std::sqrt(lx * lx + ly * ly + lz * lz);
                    if (len < 1e-3f) { lx = 0.0f; ly = 0.0f; lz = 1.0f; len = 1.0f; }
                }
                const float k = 3.0f / len;
                tx = ox + lx * k;
                ty = oy + ly * k;
                tz = oz + lz * k;
            }
            g_segs.push_back({{ox, oy, oz}, {tx, ty, tz}, color, 0.9f});
        }
    }
    if (g_segs.empty() && g_tris.empty()) return true;
    thickenSegs();

    std::uint64_t holder = 0;
    float saved[4]{};
    if (!readQword(g_sc + kScColorHolder, holder) || !plausible(holder) || !safeRead(holder, saved, sizeof(saved))) return false;

    setMark("W");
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
    if (g_drawCrash < 1) {
        constexpr std::size_t kChunkTris = 8190;
        for (std::size_t i = 0; i < g_tris.size(); i += kChunkTris) {
            const std::size_t n = std::min(kChunkTris, g_tris.size() - i);
            tessBegin(tess, nullptr, 2, static_cast<int>(n * 3), 0);  // TriangleList
            int lastColor = -1;
            for (std::size_t k = i; k < i + n; ++k) {
                const Tri& t = g_tris[k];
                if (t.color != lastColor) {
                    tessColor(tess, kPal[t.color][0], kPal[t.color][1], kPal[t.color][2], kFillAlpha);
                    lastColor = t.color;
                }
                for (const auto& v : t.v) tessVertex(tess, v[0] - g_cam[0], v[1] - g_cam[1], v[2] - g_cam[2]);
            }
            char meshData[kMeshDataSize]{};
            renderMesh(sc, tess, g_fill.data, meshData);
        }
    }
    constexpr std::size_t kChunkLines = 8192;
    for (std::size_t i = 0; i < g_segs.size(); i += kChunkLines) {
        const std::size_t n = std::min(kChunkLines, g_segs.size() - i);
        tessBegin(tess, nullptr, 4, static_cast<int>(n * 2), 0);
        int lastColor = -1;
        float lastAlpha = -1.0f;
        for (std::size_t k = i; k < i + n; ++k) {
            const Seg& s = g_segs[k];
            if (s.color != lastColor || s.alpha != lastAlpha) {
                tessColor(tess, kPal[s.color][0], kPal[s.color][1], kPal[s.color][2], s.alpha);
                lastColor = s.color;
                lastAlpha = s.alpha;
            }
            tessVertex(tess, s.a[0] - g_cam[0], s.a[1] - g_cam[1], s.a[2] - g_cam[2]);
            tessVertex(tess, s.b[0] - g_cam[0], s.b[1] - g_cam[1], s.b[2] - g_cam[2]);
        }
        char meshData[kMeshDataSize]{};
        renderMesh(sc, tess, g_fill.data, meshData);
    }
    t_inDraw = false;

    std::memcpy(reinterpret_cast<void*>(holder), saved, sizeof(saved));
    reinterpret_cast<std::uint8_t*>(holder)[kHolderDirty] = 1;
    setMark("-");
    return true;
}


// ---------------------------------------------------------------- fallback sem contorno de selecao
// O desenho original so acontecia dentro do hook do renderMeshImmediately (R1/R2), que o jogo so chama
// quando existe o contorno de selecao do bloco (mirando num bloco ao alcance). Olhando pro ceu ou pra
// longe nao havia nenhum evento valido e o ESP sumia. Aqui o desenho tambem e tentado ao fim da chamada
// do hook D (metodo do LevelRendererPlayer, 1x por frame no passe do mundo), achando o ScreenContext
// pelos argumentos da chamada ou pelo ultimo passe do mundo que ja desenhou com sucesso.
bool looksLikeScreenContext(std::uint64_t sc, std::uint64_t& tessOut) {
    std::uint64_t t = 0;
    if (!plausible(sc) || (sc & 7) || !readQword(sc + kScTess, t) || !plausible(t)) return false;
    std::uint64_t holder = 0;
    if (!readQword(sc + kScColorHolder, holder) || !plausible(holder)) return false;
    if (g_tess && t != g_tess && t != g_worldTess) return false;  // tessellator conhecido tem que bater
    tessOut = t;
    return true;
}

void drawFallback(std::uint64_t a1, std::uint64_t a2, std::uint64_t a3) {
    if (g_drewFrame || !g_cfgEnabled.load() || !g_fillOk || !g_haveCam) return;
    const std::uint64_t cands[4] = {a1, a2, a3, g_worldSc};
    for (const std::uint64_t c : cands) {
        std::uint64_t t = 0;
        if (!c || !looksLikeScreenContext(c, t)) continue;
        const std::uint64_t oldSc = g_sc, oldTess = g_tess;
        g_sc = c;
        g_tess = t;
        if (drawEsp()) {
            g_drewFrame = true;
            g_worldSc = c;
            g_worldTess = t;
            if (g_drawViaD.fetch_add(1, std::memory_order_relaxed) == 0)
                ck("fallback D desenhou (sc=%p tess=%p, origem=%s)", reinterpret_cast<void*>(c), reinterpret_cast<void*>(t),
                   c == a1 ? "a1" : c == a2 ? "a2" : c == a3 ? "a3" : "ultimo passe");
            return;
        }
        g_sc = oldSc;
        g_tess = oldTess;
    }
}

// ---------------------------------------------------------------- hooks
template <int I>
std::uint64_t detour(std::uint64_t a0, std::uint64_t a1, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4,
                     std::uint64_t a5, std::uint64_t a6, std::uint64_t a7) {
    const Fn orig = reinterpret_cast<Fn>(g_orig[I]);
    if (t_inDraw) return orig(a0, a1, a2, a3, a4, a5, a6, a7);
    g_calls[I].fetch_add(1, std::memory_order_relaxed);
    const int tid = myTid();
    if (I == kU) {
        int expected = 0;
        g_renderTid.compare_exchange_strong(expected, tid);
    }
    const bool onRender = tid == g_renderTid.load(std::memory_order_relaxed);
    if (onRender) {
        if (I == kD && plausible(a0)) g_lrp = a0;
        if (I == kR1 || I == kR2) {
            if (plausible(a0)) g_sc = a0;
            if (plausible(a1)) g_tess = a1;
        }
    }
    const std::uint64_t result = orig(a0, a1, a2, a3, a4, a5, a6, a7);
    if (onRender) {
        if (I == kU) {
            if (!g_drewFrame && g_rEvt.load() > 0) g_drawMiss.fetch_add(1, std::memory_order_relaxed);
            g_drewFrame = false;
            g_rEvt.store(0);
            g_frames.fetch_add(1);
            onFrame(a2);
        } else if (I == kR1 || I == kR2) {
            const std::uint64_t evt = g_rEvt.fetch_add(1) + 1;
            if (!g_drewFrame && evt <= 64 && drawEsp()) {
                g_drewFrame = true;
                g_worldSc = g_sc;
                g_worldTess = g_tess;
            }
        } else if (I == kD) {
            drawFallback(a1, a2, a3);
        }
    }
    return result;
}

// getBlock: so captura o BlockSource das chamadas reais da thread de render (fase de captura).
std::uint64_t detourG(std::uint64_t a0, std::uint64_t a1, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4,
                      std::uint64_t a5, std::uint64_t a6, std::uint64_t a7) {
    if (g_capOn && g_capTotal < 100000 && myTid() == g_renderTid.load(std::memory_order_relaxed)) {
        ++g_capTotal;
        bool found = false;
        for (int i = 0; i < g_capN; ++i)
            if (g_caps[i].bs == a0) {
                ++g_caps[i].count;
                found = true;
                break;
            }
        if (!found && g_capN < 8 && plausible(a0)) g_caps[g_capN++] = {a0, 1};
    }
    return reinterpret_cast<Fn>(g_orig[kG])(a0, a1, a2, a3, a4, a5, a6, a7);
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

void reporterLoop() {
    for (int report = 0; report < 600; ++report) {
        std::this_thread::sleep_for(std::chrono::seconds(3));
        logf("=== relatorio %d  t=%.1fs ===", report, (nowMs() - g_startMs) / 1000.0);
        std::string calls;
        for (int i = 0; i < kHooks; ++i) {
            char piece[64];
            std::snprintf(piece, sizeof(piece), " %s=%llu", kHookName[i], (unsigned long long)g_calls[i].load());
            calls += piece;
        }
        logf("  chamadas:%s", calls.c_str());
        logf("  frames=%llu framesNoMundo=%llu enabled=%d materiais=%s(%s) direcao=%d",
             (unsigned long long)g_frames.load(), (unsigned long long)g_worldFrames, g_cfgEnabled.load() ? 1 : 0,
             g_fillOk ? "ok" : "nao", g_fillName, g_haveDir ? 1 : 0);
        logf("  BlockSource=%p (%s) minY=%d maxH=%d capturas=%d/%u", reinterpret_cast<void*>(g_bs), g_bsOrigin.c_str(), g_minY,
             g_maxH, g_capN, g_capTotal);
        logf("  nome: typeOff=0x%x nameOff=0x%x calibrado=%d quebrado=%d validos=%d invalidos=%d", g_typeOff, g_nameOff,
             g_nameCalibrated ? 1 : 0, g_nameBroken ? 1 : 0, g_nameValid.load(), g_nameInvalid.load());
        logf("  scan: chunks=%zu cursor=%zu sub=%d passes=%llu getBlock=%llu ultimaFatia=%.2fms", g_scan.order.size(), g_scan.ci,
             g_scan.sy, (unsigned long long)g_scan.passes, (unsigned long long)g_scanCalls.load(), g_scanMsX100.load() / 100.0);
        logf("  scanner rapido: estado=%d quebrado=%d passadas=%llu chunksCarregados=%d tiposDesconhecidos=%d", g_fastState.load(),
             g_fastBroken ? 1 : 0, (unsigned long long)g_fast.passes, g_fast.loaded, g_fastUnknown.load());
        logf("  rotacao: pitch=%.1f yaw=%.1f (direcao=%d)", g_pitch, g_yaw, g_haveDir ? 1 : 0);
        logf("  minerios achados=%d desenhados=%d framesSemDesenho=%llu desenhosViaD=%llu | crashes: scan=%d desenho=%d", g_snapCount.load(), g_drawnLast.load(), (unsigned long long)g_drawMiss.load(), (unsigned long long)g_drawViaD.load(), g_scanCrash, g_drawCrash);
        std::shared_ptr<const std::vector<Hit>> snap;
        {
            std::lock_guard<std::mutex> lock(g_snapMutex);
            snap = g_snap;
        }
        if (snap) {
            int counts[K_COUNT]{};
            for (const Hit& h : *snap)
                if (h.kind < K_COUNT) ++counts[h.kind];
            std::string text;
            for (int k = 1; k < K_COUNT; ++k) {
                char piece[48];
                std::snprintf(piece, sizeof(piece), " %s=%d", kKindKey[k], counts[k]);
                text += piece;
            }
            logf("  por tipo:%s", text.c_str());
        }
        logf("  camera: %.1f %.1f %.1f", g_cam[0], g_cam[1], g_cam[2]);
    }
}

void installMod() {
    bool expected = false;
    if (!g_installing.compare_exchange_strong(expected, true)) return;
    if (!findLibrary(g_base, g_end)) {
        g_installing.store(false);
        return;
    }
    mkdir(KDIR, 0755);
    unlink(KDIR "betterores_log.txt");
    g_log = std::fopen(KDIR "betterores_log.txt", "w");
    g_ckFd = open(KDIR "betterores_ck.txt", O_WRONLY | O_CREAT | O_APPEND, 0644);
    ck("=== sessao iniciada === base=0x%llx", (unsigned long long)g_base);
    loadStateAndAttributeCrash();
    loadConfig();
    logf("BetterOres 0.2 alpha. base=0x%llx fim=0x%llx", (unsigned long long)g_base, (unsigned long long)g_end);
    logf("  estado: scancrash=%d drawcrash=%d skipA=%d badmat=%u", g_scanCrash, g_drawCrash, g_skipA, g_badMat);
    {
        std::lock_guard<std::mutex> lock(g_snapMutex);
        g_snap = std::make_shared<const std::vector<Hit>>();
    }
    std::thread(fastSigThread).detach();
    std::thread(fullbrightResolveThread).detach();
    void* detours[kHooks] = {reinterpret_cast<void*>(&detour<0>), reinterpret_cast<void*>(&detour<1>),
                             reinterpret_cast<void*>(&detour<2>), reinterpret_cast<void*>(&detour<3>),
                             reinterpret_cast<void*>(&detour<4>), reinterpret_cast<void*>(&detourG)};
    for (int i = 0; i < kHooks; ++i) {
        void* target = reinterpret_cast<void*>(g_base + kHookOff[i]);
        const int result = pl::memory::hook(target, detours[i], &g_orig[i]);
        logf("  hook %s @%p resultado=%d original=%p", kHookName[i], target, result, g_orig[i]);
    }
    g_installed.store(true);
    std::thread(reporterLoop).detach();
}

void* dlopenDetour(const char* filename, int flags) {
    void* handle = g_dlopenOriginal ? g_dlopenOriginal(filename, flags) : nullptr;
    if (handle && filename && !(flags & RTLD_NOLOAD) && std::strstr(filename, "libminecraftpe.so")) installMod();
    return handle;
}

bool launcherContext() {
    int fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) return false;
    char command[256]{};
    const auto size = read(fd, command, sizeof(command) - 1);
    close(fd);
    if (size <= 0) return false;
    return std::strcmp(command, "org.levimc.launcher") == 0 ||
           std::strcmp(command, "org.levimc.launcher:minecraft") == 0 ||
           std::strcmp(command, "com.mojang.minecraftpe") == 0;
}

}  // namespace

class BetterOresMod {
public:
    static BetterOresMod& instance() {
        static BetterOresMod mod;
        return mod;
    }

    bool load(pl::mod::ModContext&) {
        if (!launcherContext()) return true;
        std::uintptr_t base = 0, end = 0;
        if (findLibrary(base, end)) return true;  // ja carregada: instala no enable()
        void* libdl = dlopen("libdl.so", RTLD_NOW | RTLD_NOLOAD);
        if (!libdl) libdl = dlopen("libdl.so", RTLD_NOW);
        if (!libdl) return true;
        void* symbol = dlsym(libdl, "dlopen");
        if (symbol) {
            pl::memory::hook(symbol, reinterpret_cast<void*>(&dlopenDetour), reinterpret_cast<void**>(&g_dlopenOriginal));
        }
        dlclose(libdl);
        return true;
    }

    bool enable(pl::mod::ModContext&) {
        if (!launcherContext()) return true;
        std::uintptr_t base = 0, end = 0;
        if (findLibrary(base, end)) installMod();
        loadConfig();
        registerMenu();
        {
            std::lock_guard<std::mutex> lock(g_fbMutex);
            fbApplyLocked(g_cfgFullbright.load());
        }
        return true;
    }

    bool disable(pl::mod::ModContext&) {
        {
            std::lock_guard<std::mutex> lock(g_fbMutex);
            fbApplyLocked(false);
        }
        pl::modmenu::unregisterModule(kModuleId);
        return true;
    }
    bool unload(pl::mod::ModContext&) { return true; }
};

PL_REGISTER_MOD(BetterOresMod, BetterOresMod::instance())
