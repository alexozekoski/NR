// NightreignFreeCam - camera livre em modo espectador para ELDEN RING NIGHTREIGN.
// DLL nativa para o Mod Engine 3 (me3). Uso somente offline, com o anti-cheat desligado.
//
// Como funciona (nenhum arquivo e nenhum codigo do jogo e alterado):
//  1. O jogo guarda, numa tabela de dados, o ponteiro da funcao "CSCameraStep::STEP_Update",
//     que roda uma vez por quadro e decide qual camera vai para a tela. O mod troca esse
//     ponteiro (na memoria) por uma funcao propria, que chama a original em seguida.
//  2. O gerenciador de cameras do jogo (CSCamera) tem 4 cameras e um campo de prioridades.
//     Com a camera livre ligada, o mod escreve a posicao/rotacao na camera 4 e marca a
//     prioridade mais alta; o proprio jogo copia essa camera para a tela.
//  3. Enquanto o controle esta movendo a camera, a leitura do controle feita pelo jogo
//     (XInputGetState) recebe um estado "neutro", para o personagem nao andar junto.

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <atomic>
#include "scan.h"

// ---------------------------------------------------------------------------------------
// Estruturas do XInput (declaradas aqui para nao depender de bibliotecas extras)
// ---------------------------------------------------------------------------------------
struct XiGamepad {
    WORD  wButtons;
    BYTE  bLeftTrigger, bRightTrigger;
    SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY;
};
struct XiState { DWORD dwPacketNumber; XiGamepad Gamepad; };

enum : WORD {
    PAD_DPAD_UP = 0x0001, PAD_DPAD_DOWN = 0x0002, PAD_DPAD_LEFT = 0x0004, PAD_DPAD_RIGHT = 0x0008,
    PAD_START = 0x0010, PAD_BACK = 0x0020, PAD_L3 = 0x0040, PAD_R3 = 0x0080,
    PAD_LB = 0x0100, PAD_RB = 0x0200, PAD_A = 0x1000, PAD_B = 0x2000, PAD_X = 0x4000, PAD_Y = 0x8000,
};

typedef DWORD (WINAPI* XInputGetStateFn)(DWORD, XiState*);
typedef void (*StepFn)(void* self, void* arg);

// ---------------------------------------------------------------------------------------
// Configuracao (NightreignFreeCam.ini, na mesma pasta da DLL)
// ---------------------------------------------------------------------------------------
struct Config {
    float velocidade      = 8.0f;    // metros por segundo
    float multRapido      = 5.0f;    // segurando RB
    float multLento       = 0.2f;    // segurando LB
    float velocidadeGiro  = 2.4f;    // radianos por segundo com o analogico no maximo
    float zonaMorta       = 0.18f;   // 0..1
    int   inverterY       = 0;       // inverte olhar para cima/baixo
    int   inverterX       = 0;       // inverte olhar para os lados
    int   inverterFrente  = 0;       // inverte frente/tras
    int   bip             = 1;       // som ao trocar de modo
    int   teclaAlternar   = VK_F8;   // tecla do teclado que troca de modo (0 = desligada)
    int   comboAlternar   = PAD_L3 | PAD_R3;  // botoes do controle que trocam de modo
    int   bloquearControle = 1;      // esconde o controle do jogo enquanto ele move a camera
    // Avancado: posicoes dentro do gerenciador de cameras do jogo (versao 1.03.x)
    int   offCamTela      = 0x00;    // camera que vai para a tela
    int   offCamLivre     = 0x18;    // camera 4, usada pelo mod
    int   offPrioridade   = 0x20;    // campo de prioridades
    int   bitPrioridade   = 0x20;    // prioridade mais alta = usar a camera 4
};

// Posicoes dentro de uma camera do jogo (CSCam)
static const int CAM_MATRIX = 0x10;  // 4 linhas de 4 floats: direita, cima, frente, posicao
static const int CAM_FOV    = 0x50;  // campo de visao, em radianos

// ---------------------------------------------------------------------------------------
// Estado global
// ---------------------------------------------------------------------------------------
static HMODULE          g_self = nullptr;
static uint8_t*         g_game = nullptr;
static Config           g_cfg;
static char             g_dir[MAX_PATH] = "";

static StepFn           g_origUpdate = nullptr;
static void**           g_cameraGlobal = nullptr;   // variavel do jogo que aponta para o CSCamera
static XInputGetStateFn g_realXInput = nullptr;

// 0 = desligado; 1 = camera livre (controle move a camera);
// 2 = camera fixa (camera parada onde ficou, controle volta para o personagem)
static std::atomic<int>       g_mode{0};
static std::atomic<ULONGLONG> g_lastFrameMs{0};
static std::atomic<DWORD>     g_blankEpoch{0};

struct Vec3 { float x, y, z; };
static Vec3  g_pos = {0, 0, 0};
static Vec3  g_lastWritten = {0, 0, 0};
static Vec3  g_fh = {0, 0, 1};       // "frente" horizontal no momento em que a camera foi ligada
static Vec3  g_rh = {1, 0, 0};       // "direita" horizontal no mesmo momento
static float g_yaw = 0, g_pitch = 0;
static float g_fov = 0.75f, g_fov0 = 0.75f;
static float g_speed = 8.0f;
static bool  g_captured = false;
static bool  g_prevToggle = false;
static LARGE_INTEGER g_qpcFreq = {}, g_qpcLast = {};
static int   g_padIndex = -1;
static ULONGLONG g_padRescanMs = 0;

// ---------------------------------------------------------------------------------------
// Registro em arquivo (NightreignFreeCam.log) - ajuda a descobrir problemas
// ---------------------------------------------------------------------------------------
static void Log(const char* fmt, ...) {
    char path[MAX_PATH + 32];
    snprintf(path, sizeof(path), "%sNightreignFreeCam.log", g_dir);
    FILE* f = fopen(path, "a");
    if (!f) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(f, "[%02d:%02d:%02d] ", t.wHour, t.wMinute, t.wSecond);
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f);
    fclose(f);
}

// ---------------------------------------------------------------------------------------
// Leitura do .ini
// ---------------------------------------------------------------------------------------
static float IniFloat(const char* ini, const char* sec, const char* key, float def) {
    char buf[64];
    GetPrivateProfileStringA(sec, key, "", buf, sizeof(buf), ini);
    if (!buf[0]) return def;
    for (char* p = buf; *p; p++) if (*p == ',') *p = '.';
    return (float)atof(buf);
}
static int IniInt(const char* ini, const char* sec, const char* key, int def) {
    char buf[64];
    GetPrivateProfileStringA(sec, key, "", buf, sizeof(buf), ini);
    if (!buf[0]) return def;
    return (int)strtol(buf, nullptr, 0);   // aceita decimal e 0x...
}
static void LoadConfig() {
    char ini[MAX_PATH + 32];
    snprintf(ini, sizeof(ini), "%sNightreignFreeCam.ini", g_dir);
    Config c;
    c.velocidade       = IniFloat(ini, "camera", "velocidade", c.velocidade);
    c.multRapido       = IniFloat(ini, "camera", "multiplicadorRapido", c.multRapido);
    c.multLento        = IniFloat(ini, "camera", "multiplicadorLento", c.multLento);
    c.velocidadeGiro   = IniFloat(ini, "camera", "velocidadeGiro", c.velocidadeGiro);
    c.zonaMorta        = IniFloat(ini, "controle", "zonaMorta", c.zonaMorta);
    c.inverterY        = IniInt(ini, "controle", "inverterY", c.inverterY);
    c.inverterX        = IniInt(ini, "controle", "inverterX", c.inverterX);
    c.inverterFrente   = IniInt(ini, "controle", "inverterFrente", c.inverterFrente);
    c.comboAlternar    = IniInt(ini, "controle", "comboAlternar", c.comboAlternar);
    c.bloquearControle = IniInt(ini, "controle", "bloquearControle", c.bloquearControle);
    c.teclaAlternar    = IniInt(ini, "geral", "teclaAlternar", c.teclaAlternar);
    c.bip              = IniInt(ini, "geral", "bip", c.bip);
    c.offCamTela       = IniInt(ini, "avancado", "offCamTela", c.offCamTela);
    c.offCamLivre      = IniInt(ini, "avancado", "offCamLivre", c.offCamLivre);
    c.offPrioridade    = IniInt(ini, "avancado", "offPrioridade", c.offPrioridade);
    c.bitPrioridade    = IniInt(ini, "avancado", "bitPrioridade", c.bitPrioridade);
    if (c.zonaMorta < 0.0f) c.zonaMorta = 0.0f;
    if (c.zonaMorta > 0.9f) c.zonaMorta = 0.9f;
    if (c.velocidade <= 0.0f) c.velocidade = 8.0f;
    if ((c.comboAlternar & 0xFFFF) == 0) c.comboAlternar = PAD_L3 | PAD_R3;
    g_cfg = c;
    g_speed = c.velocidade;
}

// ---------------------------------------------------------------------------------------
// Matematica
// ---------------------------------------------------------------------------------------
static inline Vec3  add(Vec3 a, Vec3 b)   { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
static inline Vec3  sub(Vec3 a, Vec3 b)   { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
static inline Vec3  mul(Vec3 a, float s)  { return {a.x * s, a.y * s, a.z * s}; }
static inline float dot(Vec3 a, Vec3 b)   { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline float len(Vec3 a)           { return sqrtf(dot(a, a)); }
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline bool  finite3(Vec3 a)       { return std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.z); }

static inline Vec3 ReadVec3(const uint8_t* p) { Vec3 v; memcpy(&v, p, sizeof(v)); return v; }

// Direcoes atuais da camera a partir de yaw/pitch
static void Basis(Vec3* right, Vec3* up, Vec3* fwd) {
    const Vec3 Y = {0, 1, 0};
    float cy = cosf(g_yaw), sy = sinf(g_yaw), cp = cosf(g_pitch), sp = sinf(g_pitch);
    Vec3 h = add(mul(g_fh, cy), mul(g_rh, sy));     // frente horizontal
    *right = sub(mul(g_rh, cy), mul(g_fh, sy));
    *fwd   = add(mul(h, cp), mul(Y, sp));
    *up    = sub(mul(Y, cp), mul(h, sp));
}

// ---------------------------------------------------------------------------------------
// Controle
// ---------------------------------------------------------------------------------------
static bool ReadPad(XiState* out) {
    if (!g_realXInput) return false;
    if (g_padIndex >= 0) {
        if (g_realXInput((DWORD)g_padIndex, out) == ERROR_SUCCESS) return true;
        g_padIndex = -1;
    }
    // Procurar controle em todas as portas e lento quando nao ha nenhum; faz so a cada 2 s.
    ULONGLONG now = GetTickCount64();
    if (now < g_padRescanMs) return false;
    g_padRescanMs = now + 2000;
    for (DWORD i = 0; i < 4; i++) {
        if (g_realXInput(i, out) == ERROR_SUCCESS) { g_padIndex = (int)i; return true; }
    }
    return false;
}

// Aplica zona morta circular e curva suave a um analogico
static void Stick(SHORT sx, SHORT sy, float* ox, float* oy) {
    float x = sx / 32767.0f, y = sy / 32767.0f;
    float m = sqrtf(x * x + y * y);
    float dz = g_cfg.zonaMorta;
    if (m <= dz || m < 1e-5f) { *ox = 0; *oy = 0; return; }
    float t = clampf((m - dz) / (1.0f - dz), 0.0f, 1.0f);
    float k = (t * t) / m;                           // curva quadratica: mais precisao perto do centro
    *ox = x * k; *oy = y * k;
}

// Funcao que o jogo passa a chamar no lugar do XInputGetState
static DWORD WINAPI HookedXInputGetState(DWORD index, XiState* state) {
    DWORD r = g_realXInput(index, state);
    if (r != ERROR_SUCCESS || !state) return r;
    WORD combo = (WORD)g_cfg.comboAlternar;
    bool frameAlive = (GetTickCount64() - g_lastFrameMs.load()) < 250;   // so bloqueia dentro da partida
    if (g_cfg.bloquearControle && g_mode.load() == 1 && frameAlive) {
        memset(&state->Gamepad, 0, sizeof(state->Gamepad));
        state->dwPacketNumber = 0x7F000000u + g_blankEpoch.load();
    } else if ((state->Gamepad.wButtons & combo) == combo) {
        state->Gamepad.wButtons &= (WORD)~combo;     // o jogo nao enxerga o combo de alternar
    }
    return r;
}

// ---------------------------------------------------------------------------------------
// Camera
// ---------------------------------------------------------------------------------------
static void Capture(const uint8_t* camTela) {
    const Vec3 Y = {0, 1, 0};
    Vec3 r0 = ReadVec3(camTela + CAM_MATRIX + 0x00);
    Vec3 f0 = ReadVec3(camTela + CAM_MATRIX + 0x20);
    Vec3 p0 = ReadVec3(camTela + CAM_MATRIX + 0x30);
    float fov; memcpy(&fov, camTela + CAM_FOV, 4);
    if (!finite3(r0) || !finite3(f0) || !finite3(p0) || len(f0) < 1e-4f) {
        r0 = {1, 0, 0}; f0 = {0, 0, 1};
    }
    f0 = mul(f0, 1.0f / len(f0));
    Vec3 fh = {f0.x, 0, f0.z};
    if (len(fh) < 1e-3f) fh = {0, 0, 1};
    fh = mul(fh, 1.0f / len(fh));
    Vec3 rh = sub(sub(r0, mul(Y, dot(r0, Y))), mul(fh, dot(r0, fh)));
    if (len(rh) < 1e-3f) rh = {fh.z, 0, -fh.x};
    rh = mul(rh, 1.0f / len(rh));
    g_fh = fh; g_rh = rh;
    g_yaw = 0.0f;
    g_pitch = asinf(clampf(f0.y, -1.0f, 1.0f));
    g_pos = finite3(p0) ? p0 : Vec3{0, 0, 0};
    g_lastWritten = g_pos;
    if (!std::isfinite(fov) || fov < 0.05f || fov > 3.0f) fov = 0.75f;
    g_fov = g_fov0 = fov;
    g_captured = true;
    Log("camera ligada em (%.1f, %.1f, %.1f), campo de visao %.2f", g_pos.x, g_pos.y, g_pos.z, g_fov);
}

static void WriteCamera(uint8_t* cam, const uint8_t* camTela) {
    Vec3 r, u, f; Basis(&r, &u, &f);
    float m[16] = {
        r.x, r.y, r.z, 0.0f,
        u.x, u.y, u.z, 0.0f,
        f.x, f.y, f.z, 0.0f,
        g_pos.x, g_pos.y, g_pos.z, 1.0f,
    };
    memcpy(cam + CAM_MATRIX, m, sizeof(m));
    memcpy(cam + CAM_FOV, &g_fov, 4);
    memcpy(cam + CAM_FOV + 4, camTela + CAM_FOV + 4, 12);   // proporcao e planos de corte: os do jogo
    g_lastWritten = g_pos;
}

static void ApplyPad(const XiState& pad, float dt) {
    const XiGamepad& g = pad.Gamepad;
    float lx, ly, rx, ry;
    Stick(g.sThumbLX, g.sThumbLY, &lx, &ly);
    Stick(g.sThumbRX, g.sThumbRY, &rx, &ry);
    if (g_cfg.inverterX) rx = -rx;
    if (g_cfg.inverterY) ry = -ry;
    if (g_cfg.inverterFrente) ly = -ly;

    // Olhar (mais devagar quando o zoom esta fechado)
    float zoomScale = clampf(g_fov / g_fov0, 0.15f, 1.5f);
    g_yaw   += rx * g_cfg.velocidadeGiro * zoomScale * dt;
    g_pitch += ry * g_cfg.velocidadeGiro * zoomScale * dt;
    g_pitch  = clampf(g_pitch, -1.55f, 1.55f);
    if (g_yaw > 6.2831853f) g_yaw -= 6.2831853f;
    if (g_yaw < -6.2831853f) g_yaw += 6.2831853f;

    // Ajustes: zoom (cima/baixo), velocidade (esquerda/direita), Y restaura
    if (g.wButtons & PAD_DPAD_UP)    g_fov -= 0.6f * dt;
    if (g.wButtons & PAD_DPAD_DOWN)  g_fov += 0.6f * dt;
    if (g.wButtons & PAD_Y)          { g_fov = g_fov0; g_speed = g_cfg.velocidade; }
    g_fov = clampf(g_fov, 0.10f, 2.40f);
    if (g.wButtons & PAD_DPAD_RIGHT) g_speed *= expf(1.2f * dt);
    if (g.wButtons & PAD_DPAD_LEFT)  g_speed *= expf(-1.2f * dt);
    g_speed = clampf(g_speed, 0.25f, 400.0f);

    // Mover
    float speed = g_speed;
    if (g.wButtons & PAD_RB) speed *= g_cfg.multRapido;
    if (g.wButtons & PAD_LB) speed *= g_cfg.multLento;
    float upDown = (g.bRightTrigger - g.bLeftTrigger) / 255.0f;
    Vec3 r, u, f; Basis(&r, &u, &f);
    Vec3 move = add(add(mul(f, ly), mul(r, lx)), Vec3{0, upDown, 0});
    g_pos = add(g_pos, mul(move, speed * dt));
}

static void CycleMode() {
    int m = g_mode.load();
    int next = (m + 1) % 3;
    if (next == 0) g_captured = false;
    if (next == 1) g_blankEpoch.fetch_add(1);
    g_mode.store(next);
    if (g_cfg.bip) MessageBeep(next == 0 ? MB_ICONHAND : (next == 1 ? MB_OK : MB_ICONASTERISK));
    Log("modo = %d (%s)", next, next == 0 ? "desligado" : next == 1 ? "camera livre" : "camera fixa");
}

static bool GameHasFocus() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0; GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

// Roda uma vez por quadro, na thread do jogo, logo antes de ele escolher a camera da tela
static void OnFrame() {
    g_lastFrameMs.store(GetTickCount64());

    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    float dt = 1.0f / 60.0f;
    if (g_qpcLast.QuadPart && g_qpcFreq.QuadPart)
        dt = (float)((double)(now.QuadPart - g_qpcLast.QuadPart) / (double)g_qpcFreq.QuadPart);
    g_qpcLast = now;
    dt = clampf(dt, 0.0f, 0.1f);

    XiState pad; memset(&pad, 0, sizeof(pad));
    bool havePad = ReadPad(&pad);

    WORD combo = (WORD)g_cfg.comboAlternar;
    bool toggle = havePad && (pad.Gamepad.wButtons & combo) == combo;
    if (!toggle && g_cfg.teclaAlternar && GameHasFocus())
        toggle = (GetAsyncKeyState(g_cfg.teclaAlternar) & 0x8000) != 0;
    if (toggle && !g_prevToggle) CycleMode();
    g_prevToggle = toggle;

    int mode = g_mode.load();
    if (mode == 0) return;

    uint8_t* mgr = (uint8_t*)*g_cameraGlobal;
    if (!mgr) return;
    uint8_t* camTela  = *(uint8_t**)(mgr + g_cfg.offCamTela);
    uint8_t* camLivre = *(uint8_t**)(mgr + g_cfg.offCamLivre);
    if (!camTela || !camLivre) return;

    if (!g_captured) {
        Capture(camTela);
    } else {
        // O jogo desloca todas as cameras quando recentraliza o mapa. Se as duas cameras
        // andaram exatamente o mesmo tanto desde o ultimo quadro, acompanha esse deslocamento.
        Vec3 d4 = sub(ReadVec3(camLivre + CAM_MATRIX + 0x30), g_lastWritten);
        Vec3 d1 = sub(ReadVec3(camTela + CAM_MATRIX + 0x30), g_lastWritten);
        if (finite3(d4) && finite3(d1) && len(d4) > 1e-4f && len(sub(d4, d1)) < 1e-3f)
            g_pos = add(g_pos, d4);
    }

    if (mode == 1 && havePad) ApplyPad(pad, dt);

    WriteCamera(camLivre, camTela);
    *(uint32_t*)(mgr + g_cfg.offPrioridade) |= (uint32_t)g_cfg.bitPrioridade;
}

// Protege o jogo: se algo inesperado acontecer dentro do mod, a camera livre se desliga
// em vez de derrubar o jogo.
static void SafeFrame() {
#ifdef _MSC_VER
    __try {
        OnFrame();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_mode.store(0);
        g_captured = false;
    }
#else
    OnFrame();
#endif
}

static void HookedUpdate(void* self, void* arg) {
    SafeFrame();
    g_origUpdate(self, arg);
}

// ---------------------------------------------------------------------------------------
// Instalacao
// ---------------------------------------------------------------------------------------
struct Found { uint32_t stepSlot, cameraGlobal, xinputSlot, imageSize; uint64_t updateFn; };

static bool ScanGame(Found* out) {
    static const char16_t kName[] = u"CSCameraStep::STEP_Update";
    scan::Section sec[32];
    uint32_t imgSize = 0;
    if (!scan::sections(g_game, sec, 32, &imgSize)) return false;
    out->imageSize = imgSize;
    out->stepSlot = scan::findStepSlot(g_game, (uint64_t)(uintptr_t)g_game, kName, 25);
    if (!out->stepSlot) return false;
    out->updateFn = scan::rd64(g_game + out->stepSlot);
    uint64_t base = (uint64_t)(uintptr_t)g_game;
    if (out->updateFn < base || out->updateFn >= base + imgSize) return false;
    out->cameraGlobal = scan::findGlobalLoad(g_game, (uint32_t)(out->updateFn - base), 0x60, imgSize);
    out->xinputSlot = scan::findImportSlot(g_game, "xinput1_4.dll", 2, "XInputGetState");
    return out->cameraGlobal != 0;
}

static bool SafeScan(Found* out) {
#ifdef _MSC_VER
    __try {
        return ScanGame(out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
#else
    return ScanGame(out);
#endif
}

static DWORD WINAPI InitThread(LPVOID) {
    LoadConfig();
    QueryPerformanceFrequency(&g_qpcFreq);
    g_game = (uint8_t*)GetModuleHandleW(nullptr);
    Log("---- NightreignFreeCam iniciado (jogo em %p) ----", (void*)g_game);

    Found f; memset(&f, 0, sizeof(f));
    bool ok = false;
    for (int i = 0; i < 40 && !ok; i++) {
        ok = SafeScan(&f);
        if (!ok) Sleep(500);
    }
    if (!ok) {
        Log("ERRO: nao achei a camera do jogo (slot=%X global=%X). Esta versao do jogo pode nao ser compativel.",
            f.stepSlot, f.cameraGlobal);
        return 0;
    }
    Log("achado: tabela de passos=+0x%X  funcao=+0x%llX  CSCamera=+0x%X  XInput=+0x%X",
        f.stepSlot, (unsigned long long)(f.updateFn - (uint64_t)(uintptr_t)g_game), f.cameraGlobal, f.xinputSlot);

    g_cameraGlobal = (void**)(g_game + f.cameraGlobal);

    // Controle: guarda a funcao verdadeira e coloca a nossa no lugar (na tabela de importacao)
    if (f.xinputSlot) {
        void** slot = (void**)(g_game + f.xinputSlot);
        // Espera o Windows preencher o campo com o endereco verdadeiro da funcao
        uintptr_t v = 0;
        for (int i = 0; i < 20; i++) {
            v = (uintptr_t)*slot;
            if (v > 0x10000 && !(v >> 63)) break;
            v = 0;
            Sleep(250);
        }
        g_realXInput = (XInputGetStateFn)v;
        if (g_realXInput && g_cfg.bloquearControle) {
            DWORD old = 0;
            if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
                InterlockedExchangePointer(slot, (void*)&HookedXInputGetState);
                VirtualProtect(slot, sizeof(void*), old, &old);
                Log("controle: leitura do jogo interceptada");
            } else {
                Log("AVISO: nao consegui interceptar o controle (erro %lu); o personagem vai se mexer junto com a camera",
                    GetLastError());
            }
        }
    }
    if (!g_realXInput) {
        HMODULE xi = LoadLibraryA("xinput1_4.dll");
        if (xi) g_realXInput = (XInputGetStateFn)GetProcAddress(xi, "XInputGetState");
        Log(g_realXInput ? "controle: usando xinput1_4.dll diretamente" : "AVISO: XInput indisponivel; use a tecla do teclado");
    }

    // Camera: troca o ponteiro da funcao de atualizacao na tabela de passos (dados, nao codigo)
    void** stepSlot = (void**)(g_game + f.stepSlot);
    g_origUpdate = (StepFn)*stepSlot;
    DWORD old = 0;
    VirtualProtect(stepSlot, sizeof(void*), PAGE_READWRITE, &old);
    InterlockedExchangePointer(stepSlot, (void*)&HookedUpdate);
    Log("camera: pronta. Aperte L3+R3 no controle (ou a tecla configurada) dentro da partida.");
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
        DWORD n = GetModuleFileNameA(inst, g_dir, MAX_PATH);
        while (n > 0 && g_dir[n - 1] != '\\' && g_dir[n - 1] != '/') n--;
        g_dir[n] = 0;
        HANDLE h = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        if (h) CloseHandle(h);
    }
    return TRUE;
}
