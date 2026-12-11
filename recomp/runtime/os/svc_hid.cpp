// Service HLE des entrées (hid) : ressource d'applet et sa mémoire partagée, que le SDK lit
// directement. On y présente une manette Pro (style FullKey) connectée en joueur 1, alimentée à
// 60 Hz par le clavier et une manette XInput de l'hôte (input.cpp).
//
// Disposition de la mémoire partagée (lue dans NpadSharedMemoryAccessor::Attach du SDK 21, identique
// à celle de la Switch 1 pour les Npad) :
//   0x9A00 + i × 0x5000 : état interne du Npad i (No1..No8 = 0..7, Handheld = 8, Other = 9)
//   0x3E200            : NpadCondition (nouveau) { u32 dernier Npad actif, u8 valide (+4),
//                        u32 type de maintien (+8), u8 initialisé (+0xc) }
// État interne Npad : +0 style, +4 mode d'assignation, +8 couleurs FullKey, +0x14 couleurs Joy-Con,
// +0x28 LIFO FullKey (puis Handheld, JoyDual… de 0x350 octets), +0x4188 type de périphérique,
// +0x4190 propriétés système, +0x419c batteries.
// LIFO : { u64 horodatage, u64 capacité (17), u64 queue, u64 nombre, 17 × { u64 séquence (impaire
// pendant l'écriture), état 0x28 } } ; état = { u64 n° d'échantillon, u64 boutons, sticks
// gauche/droit (s32 x, y), u32 attributs (bit 0 connecté), u32 réservé }. Le SDK exige des numéros
// d'échantillon consécutifs.
//
// Réglage mouse_keyboard (mode souris, hle_kbm.cpp) : la manette est présentée comme une paire de Joy-Con 2, seul
// type de manette avec lequel le jeu joue à la souris (« joycon-dual-ms », style bit 12) quand il accepte ce style,
// comme une paire de Joy-Con ordinaire (bit 2) sinon (style_npad). Le SDK lit ces deux styles avec
// GetNpadState(NpadJoyDualState) dans le LIFO JoyDual (+0x6c8, lu dans le SDK 21 : queue +0x6d8, nombre +0x6e0) ; le
// jeu exige les attributs « Joy-Con gauche et droit connectés » (bits 2 et 4). Mêmes boutons et sticks.
#include "gfx.h"
#include "settings.h"
#include "plugin.h"
#include "svc_util.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <set>
#include <thread>

namespace hos {
namespace {

constexpr uint64_t HID_SHMEM_SIZE = 0x40000;
constexpr uint64_t NPAD_BASE = 0x9A00, NPAD_STRIDE = 0x5000, NPAD_COND = 0x3E200;
constexpr uint64_t LIFO_FULLKEY = 0x28, LIFO_N = 17, LIFO_ENTRY = 0x30;
constexpr uint32_t STYLE_FULLKEY = 1u << 0, DEVICE_FULLKEY = 1u << 0;
// paire de Joy-Con 2 (mode souris) : style « joycon-dual-ms » du jeu, LIFO JoyDual, Joy-Con gauche et droit (types de
// périphérique de la Switch 1) ; attributs : connectée, Joy-Con gauche connecté, Joy-Con droit connecté
constexpr uint64_t LIFO_JOYDUAL = 0x6c8;
constexpr uint32_t STYLE_JOYDUAL2 = 1u << 12, DEVICE_JOYDUAL = (1u << 4) | (1u << 5);
constexpr uint32_t ATTR_CONNECTE = 1u << 0, ATTR_JOYDUAL = ATTR_CONNECTE | (1u << 2) | (1u << 4);

constexpr uint32_t STYLE_JOYDUAL = 1u << 2;

// Paire de Joy-Con 2 présentée comme le fait la console : selon les styles que le jeu accepte à cet instant
// (SetSupportedNpadStyleSet, commande 100), « joycon-dual-ms » (bit 12) s'il est accepté, sinon une paire de Joy-Con
// ordinaire (bit 2), sinon une manette Pro. Le jeu n'accepte le bit 12 que pour son mode souris (input.set_joycon_mode,
// main+0xba66538 : type 2 du jeu → 0x1000) ; ailleurs, la campagne solo par exemple, il demande une paire ordinaire et
// refuse sans rien dire une manette d'un autre style (le 2026-11-19 : « Einzelspieler » sans effet). Les deux LIFO
// (FullKey et JoyDual) reçoivent chaque état.
std::atomic<uint32_t> g_styles_acceptes{STYLE_JOYDUAL};
bool joycon2() { return settings().mouse_keyboard; }
uint32_t style_npad() {
    if (!joycon2()) return STYLE_FULLKEY;
    static std::atomic<uint32_t> dernier{STYLE_JOYDUAL};   // aucun style connu accepté (0 pendant un changement) : on garde
    const uint32_t a = g_styles_acceptes.load();
    if (a & STYLE_JOYDUAL2) dernier = STYLE_JOYDUAL2;
    else if (a & STYLE_JOYDUAL) dernier = STYLE_JOYDUAL;
    else if (a & STYLE_FULLKEY) dernier = STYLE_FULLKEY;
    return dernier.load();
}

std::shared_ptr<KObject>& hid_shmem() {
    static std::shared_ptr<KObject> s;
    if (!s) kernel_create_shared_memory(HID_SHMEM_SIZE, &s);
    return s;
}

std::atomic<uint32_t> g_hold_type{1};   // NpadJoyHoldType : 0 vertical, 1 horizontal

template <class T>
void st(uint8_t* p, T v) { __atomic_store_n((T*)p, v, __ATOMIC_RELEASE); }
template <class T>
T ld(const uint8_t* p) { return __atomic_load_n((const T*)p, __ATOMIC_ACQUIRE); }

void write_static(uint8_t* m) {
    uint8_t* n = m + NPAD_BASE;   // joueur 1
    st<uint32_t>(n + 0x00, style_npad());
    st<uint32_t>(n + 0x04, 0);            // assignation : double
    st<uint32_t>(n + 0x08, 0);            // couleurs FullKey : valides
    st<uint32_t>(n + 0x0c, 0x2d2d2d);     // corps
    st<uint32_t>(n + 0x10, 0xe6e6e6);     // boutons
    st<uint32_t>(n + 0x14, 0);            // couleurs Joy-Con : valides (corps, boutons du gauche puis du droit)
    st<uint32_t>(n + 0x18, 0x2d2d2d);
    st<uint32_t>(n + 0x1c, 0xe6e6e6);
    st<uint32_t>(n + 0x20, 0x2d2d2d);
    st<uint32_t>(n + 0x24, 0xe6e6e6);
    st<uint64_t>(n + LIFO_FULLKEY + 8, LIFO_N);
    if (joycon2()) st<uint64_t>(n + LIFO_JOYDUAL + 8, LIFO_N);
    st<uint32_t>(n + 0x4188, joycon2() ? DEVICE_JOYDUAL : DEVICE_FULLKEY);
    st<uint64_t>(n + 0x4190, (1u << 13) | (1u << 14) | (1u << 15));   // utilise +, -, croix
    for (int i = 0; i < 3; i++) st<uint32_t>(n + 0x419c + 4 * i, 4);   // batteries pleines
    uint8_t* c = m + NPAD_COND;
    st<uint32_t>(c + 0x0, 0);             // dernier actif : No1
    st<uint8_t>(c + 0x4, 1);
    st<uint32_t>(c + 0x8, g_hold_type.load());
    st<uint8_t>(c + 0xc, 1);
}

void lifo_push(uint8_t* L, uint64_t sample, const HostPad& p, uint32_t attr) {
    uint64_t tail = ld<uint64_t>(L + 0x10), count = ld<uint64_t>(L + 0x18);
    uint64_t nt = (tail + 1) % LIFO_N;
    uint8_t* e = L + 0x20 + nt * LIFO_ENTRY;
    uint64_t seq = ld<uint64_t>(e);
    seq = (seq | 1) + 1;                  // pair suivant
    st<uint64_t>(e, seq - 1);             // impair : écriture en cours
    uint8_t* s = e + 8;
    memcpy(s + 0x00, &sample, 8);
    memcpy(s + 0x08, &p.buttons, 8);
    memcpy(s + 0x10, &p.lx, 4);
    memcpy(s + 0x14, &p.ly, 4);
    memcpy(s + 0x18, &p.rx, 4);
    memcpy(s + 0x1c, &p.ry, 4);
    const uint32_t rsv = 0;
    memcpy(s + 0x20, &attr, 4);
    memcpy(s + 0x24, &rsv, 4);
    st<uint64_t>(e, seq);
    st<uint64_t>(L + 0x00, sample);
    st<uint64_t>(L + 0x10, nt);
    st<uint64_t>(L + 0x18, std::min<uint64_t>(count + 1, LIFO_N - 1));
}

// état du joueur 1 dans le LIFO FullKey, et dans le LIFO JoyDual pour la paire de Joy-Con 2 ; style présenté tenu à
// jour (il suit les styles acceptés par le jeu)
void push_npad(uint8_t* m, uint64_t sample, const HostPad& p) {
    uint8_t* n = m + NPAD_BASE;
    if (joycon2()) {
        const uint32_t s = style_npad();
        if (ld<uint32_t>(n) != s) {
            st<uint32_t>(n, s);
            HLOG("hid", "player 1 now shown as %s (styles accepted by the game: 0x%x)",
                 s == STYLE_JOYDUAL2 ? "a Joy-Con 2 pair with mouse (joycon-dual-ms)"
                 : s == STYLE_JOYDUAL ? "a Joy-Con pair (joycon-dual)" : "a Pro controller",
                 g_styles_acceptes.load());
        }
        lifo_push(n + LIFO_JOYDUAL, sample, p, ATTR_JOYDUAL);
    }
    lifo_push(n + LIFO_FULLKEY, sample, p, ATTR_CONNECTE);
}

void input_thread() {
    uint64_t sample = 0, last_buttons = ~0ull;
    int last_xinput = -1;
    // RECOMP_INPUT_LOG=1 : chaque changement de boutons et chaque (dé)connexion de la manette XInput
    static const bool input_log = getenv("RECOMP_INPUT_LOG") != nullptr;
    auto next = std::chrono::steady_clock::now();
    for (;;) {
        next += std::chrono::microseconds(16667);
        std::this_thread::sleep_until(next);
        uint8_t* m = kernel_shmem_ptr(hid_shmem().get());
        if (!m) continue;
        HostPad p = host_poll_input();
        plugin_filtrer_pad(0, &p.buttons, &p.lx, &p.ly, &p.rx, &p.ry);   // greffons (input_filter)
        st<uint32_t>(m + NPAD_COND + 0x8, g_hold_type.load());
        push_npad(m, ++sample, p);
        if (p.buttons != last_buttons && (g_verbose >= 2 || input_log))
            HLOG("hid", "buttons 0x%llx, sticks (%d,%d) (%d,%d)", (unsigned long long)p.buttons, p.lx, p.ly,
                 p.rx, p.ry);
        if (input_log && (int)p.xinput != last_xinput)
            HLOG("hid", "host XInput controller %s", p.xinput ? "present" : "absent");
        last_buttons = p.buttons;
        last_xinput = p.xinput;
    }
}

void start_input() {
    static std::once_flag once;
    std::call_once(once, [] {
        uint8_t* m = kernel_shmem_ptr(hid_shmem().get());
        write_static(m);
        push_npad(m, 0, HostPad{});   // un premier état « connecté »
        std::thread(input_thread).detach();
        HLOG("hid", "emulated %s connected (player 1)",
             joycon2() ? "Joy-Con 2 pair (mouse mode)" : "Pro controller");
    });
}

std::shared_ptr<Service> make_applet_resource() {
    return svc("hid:IAppletResource", [](Request& r) {
        if (r.cmd == 0) {   // GetSharedMemoryHandle
            start_input();
            r.out_copy.push_back(kernel_new_handle(hid_shmem()));
            return true;
        }
        return false;
    });
}

// commandes connues qui renvoient un handle d'événement (copie)
const std::set<uint32_t> k_event_cmds = {40, 106, 211, 309, 525, 1001};

std::shared_ptr<Service> make_hid(const char* n) {
    return svc(n, [](Request& r) {
        if (r.cmd == 0) {   // CreateAppletResource(aruid)
            r.out_objects.push_back(make_applet_resource());
            return true;
        }
        if (k_event_cmds.count(r.cmd)) {
            static Event e(false, "svc_hid.cpp:40");
            r.out_copy.push_back(e.copy());
            return true;
        }
        if (r.cmd == 200 && r.in_size >= 4) {   // GetVibrationDeviceInfo(handle) → { type, position }
            // poignée { style, joueur, côté (0 gauche, 1 droite), - } : moteur linéaire (vibration HD) de ce côté
            const uint32_t h = r.arg<uint32_t>(0);
            const uint32_t info[2] = {1, ((h >> 16) & 0xff) == 1 ? 2u : 1u};
            r.out.assign((const uint8_t*)info, (const uint8_t*)info + 8);
            static bool vu = false;
            if (!vu) HLOG("hid", "GetVibrationDeviceInfo(0x%08x): linear motor", h), vu = true;
            return true;
        }
        if (r.cmd == 205) {   // IsVibrationPermitted → oui (le réglage du launcher règle l'intensité)
            r.out.assign(8, 0);
            r.out[0] = 1;
            return true;
        }
        if (r.cmd == 203) {   // CreateActiveVibrationDeviceList → IActiveVibrationDeviceList
            r.out_objects.push_back(svc("hid:IActiveVibrationDeviceList", [](Request&) { return true; }));
            return true;
        }
        if (r.cmd == 100 && r.in_size >= 4) {   // SetSupportedNpadStyleSet(styles, aruid) : suivi pour la paire de Joy-Con 2
            const uint32_t s = r.arg<uint32_t>(0);
            static std::atomic<int> nlog{0};
            if (g_styles_acceptes.exchange(s) != s && joycon2() && nlog++ < 40)
                HLOG("hid", "SetSupportedNpadStyleSet: styles 0x%x accepted by the game", s);
        }
        if (r.cmd == 101 && joycon2()) {   // GetSupportedNpadStyleSet(aruid) → styles acceptés
            // Le jeu en déduit, à la création de sa fenêtre, pour quels styles demander les capteurs de mouvement
            // (main+0xba68b5c : GetSixAxisSensorHandles avec les styles acceptés) ; 0 : aucun capteur, et sans
            // capteur le mode souris ne s'allume jamais (player_input.vscript, Joy-Con droit couché sur la tranche).
            const uint32_t s = g_styles_acceptes.load();
            r.out.assign(8, 0);
            memcpy(r.out.data(), &s, 4);
            return true;
        }
        if (r.cmd == 120 && r.in_size >= 16) {   // SetNpadJoyHoldType(aruid, type)
            g_hold_type = (uint32_t)r.arg<uint64_t>(8);
            HLOG("hid", "SetNpadJoyHoldType: arguments 0x%llx 0x%llx → type %u",
                 (unsigned long long)r.arg<uint64_t>(0), (unsigned long long)r.arg<uint64_t>(8), g_hold_type.load());
        }
        // activations, réglages (style de manette, vibrations…) : acceptés, sortie nulle.
        // Journalisées une fois pour savoir lesquelles il faudra vraiment implémenter.
        r.out.assign(0x40, 0);
        static std::mutex m;
        static std::set<uint32_t> seen;
        std::lock_guard<std::mutex> lk(m);
        if (seen.insert(r.cmd).second)
            HLOG("hid", "command %u accepted (input %zu bytes, A%zu B%zu X%zu C%zu)", r.cmd, r.in_size,
                 r.a.size(), r.b.size(), r.x.size(), r.c.size());
        return true;
    });
}

// nn::hid::SendVibrationValue(const VibrationDeviceHandle&, const VibrationValue&) : appelée par le jeu (vibrations
// HD, dont celles tirées du son par nn::hid::VibrationConverter). La poignée vient de GetVibrationDeviceHandles
// (code du SDK) : { style, joueur, côté, - } ; la valeur : { amplitude basse, fréquence basse, amplitude haute,
// fréquence haute } en flottants. Remplacée par une fonction native : la vibration va à la manette de l'hôte.
void send_vibration_value(CPUState* ctx) {
    const uint8_t* h = (const uint8_t*)ctx->x[0];
    const float* v = (const float*)ctx->x[1];
    if (h && v) host_set_vibration(h[2] == 1 ? 1 : 0, v[0], v[1], v[2], v[3]);
}

struct Registrar {
    Registrar() {
        for (const char* n : {"hid", "hid:sys", "hid:dbg"})
            register_service(n, [n] { return make_hid(n); });
    }
} g_reg;

}  // namespace

void hle_hid_init() {
    if (override_export("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE",
                        send_vibration_value))
        HLOG("hle", "rumble: nn::hid::SendVibrationValue → host controller");
}

}  // namespace hos
