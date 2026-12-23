// Greffon d'essai de l'extension « ui » (recomp/runtime/os/ui_mods.cpp) : une page « options » (ouverte depuis l'onglet
// Mods), un onglet à barre latérale, une fenêtre surgissante, des notifications, une question montrée tout de suite
// (SAR_UI_ASK_SHOW_NOW), un document, un catalogue de textes, des textures (image, icônes, avatar) et une toile. Il écrit
// ce qui lui revient dans le journal (lignes « [mod] [probe_ui] ») et ne change pas le jeu.
//
// PROBE_UI_FAULT=build, canvas ou answer : ce rappel lit l'adresse 0 (au 30e build de l'onglet, à la 30e image de la
// toile, à la réponse de la question) pour éprouver la garde des rappels ; le jeu doit continuer, sans l'interface du
// greffon, et on_fault écrire « on_fault called ».
//
//   gcc -std=c11 -O2 -Wall -Wextra -Werror -Wno-missing-field-initializers -shared -I recomp/runtime -o probe_ui.dll tools/plugin/probe_ui.c
// Installé dans mods/probe_ui/plugin/ ; mods/probe_ui/i18n/fr.json facultatif (« probe.title »: « Sonde ») ;
// lancé avec « recomp_main --mod probe_ui ». F1 : onglets Mods et Probe.
// Sur l'écran de démarrage (sar_ui_init, SAR_UI_HOST_LAUNCHER) : un élément du dock, une carte, un raccourci (Y, F au
// clavier) qui ouvre la barre latérale en tiroir, et une étape de bienvenue (PROBE_UI_WELCOME=required : obligatoire,
// Jouer attend « I agree »).
#include "plugin/sar_ui.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const SarPluginApi *api;
static const SarUiApi *ui;
// le journal de la table « ui » : le launcher n'appelle pas sar_plugin_init (api y reste NULL)
#define LOG(...) ui->log(ui->ctx, __VA_ARGS__)

static int g_on = 1, g_mode = 0;
static double g_vol = 0.5;
static char g_name[33] = "Fox", g_pass[17] = "";
static int g_presses;
static uint32_t g_tex_grad, g_tex_white;   // une image 64 x 64, un texel blanc (les couleurs unies d'une toile)
static const char *g_fault = "";            // PROBE_UI_FAULT
static int g_builds, g_frames;

// une adresse que le compilateur ne connaît pas : la lecture n'est pas retirée
static volatile uintptr_t g_zero = 0;
static void fault(const char *where) {
    LOG("faulting now in %s", where);
    (void)*(volatile int *)g_zero;
}

static void options(const SarUiBuilder *b, void *user) {
    (void)user;
    static const char *const modes[] = {"Off", "Casual", "Ranked"};
    if (b->opened) LOG("options opened");
    b->section(b, b->tr(b, "probe.section", "Settings"));
    if (b->row_toggle(b, "on", "Enabled", "Turns the probe on or off. This text is the row's tooltip.", &g_on))
        LOG("toggle -> %d", g_on), ui->setting_set(ui->ctx, "on", g_on ? "1" : "0");
    if (b->row_choice(b, "mode", "Mode", "A choice of three.", modes, 3, &g_mode)) LOG("mode -> %s", modes[g_mode]);
    if (b->row_range(b, "vol", "Volume", "A range from 0 to 1 by 0.05.", 0, 1, 0.05, "%.2f", &g_vol)) LOG("range -> %.2f", g_vol);
    if (b->row_text(b, "name", "Name", "your name", g_name, sizeof g_name, 0)) LOG("name -> '%s'", g_name);
    if (b->row_text(b, "pass", "Password", "secret", g_pass, sizeof g_pass, SAR_INPUT_PASSWORD)) LOG("password set (%zu chars)", strlen(g_pass));
    static char code[9] = "";
    SarUiTextRule rule = {.size = sizeof rule, .flags = SAR_INPUT_CODE, .min_chars = 4, .max_chars = 8, .rule = "4 to 8 letters and digits"};
    if (b->row_text2(b, "code", "Room code", "ABCD", code, sizeof code, &rule)) LOG("code -> '%s'", code);
    b->image(b, g_tex_grad, 96, 96);
    b->section(b, "Actions");
    if (b->row_action(b, "toast", "Show a toast", "F2", "A toast with a page: F2 (View) opens the popup.")) {
        SarUiToast t = {.size = sizeof t, .tone = SAR_UI_TONE_OK, .id = "hello", .title = "Probe", .text = "Pressed from the options page.", .seconds = 8, .page = "popup"};
        ui->toast(ui->ctx, &t);
    }
    if (b->row_action(b, "popup", "Open the popup", NULL, "SarUiApi.popup")) ui->popup(ui->ctx, "popup");
    static int asking;
    if (b->button(b, "reset", "Reset everything", SAR_UI_BUTTON_DANGER)) LOG("reset pressed"), asking = 1;
    if (asking) {   // the builder's question: asked each build until it has an answer
        static const char *const ans[] = {"Reset"};
        int r = b->ask(b, "confirm", "Reset?", "This is the builder's question.", ans, 1, SAR_UI_BUTTON_DANGER);
        if (r) LOG("builder ask -> %d", r), asking = 0;
    }
    char t[64];
    snprintf(t, sizeof t, "%d presses", g_presses);
    if (b->button(b, "press", "Press me", SAR_UI_BUTTON_PRIMARY)) g_presses++, LOG("press %d", g_presses);
    b->progress(b, "Progress", (float)g_vol, NULL, 0);
    b->progress(b, "Waiting", 0.0f / 0.0f, "…", 0);
    b->progress(b, "Provider", 0.6f, "Choose your provider", 0);   // un long texte : à côté de la barre, pas dessus
    b->text(b, SAR_UI_TONE_DIM, t);
}

// la toile : un triangle qui tourne (texel blanc) et l'image en dégradé, dans la boîte du canvas
static void draw_canvas(const SarUiCanvas *c, void *user) {
    (void)user;
    static float t;
    t += c->dt;
    if (!strcmp(g_fault, "canvas") && ++g_frames == 30) fault("canvas");
    const float cx = c->height * 0.5f, cy = c->height * 0.5f, r = c->height * 0.4f;
    SarDrawVert v[7];
    for (int k = 0; k < 3; k++) {
        const float a = t * 2 + k * 2.0943951f;
        v[k] = (SarDrawVert){cx + r * cosf(a), cy + r * sinf(a), 0.5f, 0.5f, k == 0 ? 0xFF3CFF7Au : k == 1 ? 0xFFFF7F3Cu : 0xFF3C7FFFu};
    }
    const float x0 = c->height * 1.2f, s = c->height * 0.8f, y0 = c->height * 0.1f;
    v[3] = (SarDrawVert){x0, y0, 0, 0, 0xFFFFFFFFu};
    v[4] = (SarDrawVert){x0 + s, y0, 1, 0, 0xFFFFFFFFu};
    v[5] = (SarDrawVert){x0 + s, y0 + s, 1, 1, 0xFFFFFFFFu};
    v[6] = (SarDrawVert){x0, y0 + s, 0, 1, 0xFFFFFFFFu};
    static const uint16_t idx[] = {0, 1, 2, 3, 4, 5, 3, 5, 6};
    SarDrawCmd cmd[2] = {{{0, 0, c->width, c->height}, g_tex_white, 0, 0, 3}, {{0, 0, c->width, c->height}, g_tex_grad, 0, 3, 6}};
    SarDrawList l = {v, idx, cmd, 7, 9, 2};
    c->triangles(c, &l, 1);
}

static void sidebar_general(const SarUiBuilder *b, void *user) {
    (void)user;
    b->heading(b, "Lobbies");
    b->list_begin(b, "lobbies", "No lobby.");
    static const char *const acts[] = {"Join", "Info"};
    for (int i = 0; i < 3; i++) {
        char id[16], title[32];
        snprintf(id, sizeof id, "lobby%d", i);
        snprintf(title, sizeof title, "Lobby %d", i + 1);
        static const char *const hosts[] = {"Falco", "Peppy", "Slippy"};
        SarUiListItem it = {.size = sizeof it, .id = id, .title = title, .detail = i == 1 ? "2/4" : "1/4", .badge = i == 0 ? 3 : 0, .subtitle = i == 2 ? "Corneria" : NULL, .tone = i == 2 ? SAR_UI_TONE_WARN : 0, .actions = acts, .n_actions = 2,
                            .icon = {.kind = SAR_UI_ICON_AVATAR, .texture = i == 1 ? g_tex_grad : 0, .name = hosts[i]}};
        int r = b->list_item2(b, &it);
        if (r) LOG("list item %s -> %d", id, r);
    }
    b->list_end(b);
    SarUiIcon ic = {.kind = SAR_UI_ICON_TEXTURE, .texture = g_tex_grad};
    if (b->card(b, "card", "A card", "Cards show a title and text and can be activated.", &ic, SAR_UI_TONE_INFO)) LOG("card");
    b->canvas(b, "canvas", 0, 160, draw_canvas, NULL);
    if (!strcmp(g_fault, "build") && ++g_builds == 30) fault("build");
}
static void sidebar_about(const SarUiBuilder *b, void *user) {
    (void)user;
    b->document(b, "readme");
    if (b->row_action(b, "url", "Open the website", "https", "open_url")) ui->open_url(ui->ctx, "https://example.com");
    if (b->row_action(b, "clip", "Copy a code", NULL, "clipboard_set")) ui->clipboard_set(ui->ctx, "PROBE-1234");
}
static void popup(const SarUiBuilder *b, void *user) {
    (void)user;
    b->text(b, 0, "A popup page: over the game, the game waits.");
    if (b->button(b, "close", "Close", SAR_UI_BUTTON_PRIMARY)) ui->popup(ui->ctx, NULL);
}

// le fond d'une colonne : l'image étirée sur toute la boîte, puis une carte sombre en retrait de 22 unités
static void draw_column_bg(const SarUiCanvas *c, void *user) {
    (void)user;
    const float W = c->width, H = c->height, m = 22 * (c->scale > 0 ? c->scale : 1);
    SarDrawVert v[8] = {{0, 0, 0, 0, 0xFFFFFFFFu}, {W, 0, 1, 0, 0xFFFFFFFFu}, {W, H, 1, 1, 0xFFFFFFFFu}, {0, H, 0, 1, 0xFFFFFFFFu},
                        {m, m, 0.5f, 0.5f, 0xEB282423u}, {W - m, m, 0.5f, 0.5f, 0xEB282423u}, {W - m, H - m, 0.5f, 0.5f, 0xEB282423u}, {m, H - m, 0.5f, 0.5f, 0xEB282423u}};
    static const uint16_t idx[] = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
    SarDrawCmd cmd[2] = {{{0, 0, W, H}, g_tex_grad, 0, 0, 6}, {{0, 0, W, H}, g_tex_white, 0, 6, 6}};
    SarDrawList l = {v, idx, cmd, 8, 12, 2};
    c->triangles(c, &l, 1);
}
// deux colonnes (comme l'invitation de MKWMP) : la carte à gauche sur son fond, le message à droite
static void columns_page(const SarUiBuilder *b, void *user) {
    (void)user;
    b->column(b, &(SarUiColumn){.size = sizeof(SarUiColumn), .weight = 1.1f, .align = SAR_UI_ALIGN_CENTER, .inset = 40,
                                .background = draw_column_bg, .flags = SAR_UI_COLUMN_DARK});
    b->spacer(b, 28);
    b->image(b, g_tex_grad, 112, 112);
    b->spacer(b, 14);
    b->text(b, SAR_UI_TONE_NORMAL, "You're invited");
    b->heading(b, "Probe");
    b->spacer(b, 22);
    if (b->button(b, "join", "Join", SAR_UI_BUTTON_PRIMARY)) LOG("columns: join");
    b->spacer(b, 28);
    b->column(b, &(SarUiColumn){.size = sizeof(SarUiColumn), .weight = 1, .align = SAR_UI_ALIGN_START});
    b->section(b, "Probe on Discord");
    b->text(b, SAR_UI_TONE_NORMAL, "Two columns side by side in a wide popup, the left one on its own background.");
    b->spacer(b, 16);
    if (b->button(b, "later", "Not now", SAR_UI_BUTTON_NORMAL)) ui->popup(ui->ctx, NULL);
    b->spacer(b, 8);
    b->text(b, SAR_UI_TONE_DIM, "example.com/probe");
    b->columns_end(b);
}

static void answered(void *user, const char *id, int32_t a) {
    (void)user;
    LOG("ask '%s' answered %d", id, a);
    if (!strcmp(g_fault, "answer")) fault("answer");
}
static void faulted(void *user) {
    (void)user;
    LOG("on_fault called");
}

// l'étape de bienvenue : une page avec un bouton qui la marque faite
static int g_welcome_required;
static void welcome_set(int done) {
    SarUiWelcome w = {.size = sizeof w, .flags = (g_welcome_required ? SAR_UI_WELCOME_REQUIRED : 0) | (done ? SAR_UI_WELCOME_DONE : 0), .id = "intro", .page = "welcome"};
    LOG("welcome %s: %d", done ? "done" : "set", ui->welcome(ui->ctx, &w));
}
static void welcome_page(const SarUiBuilder *b, void *user) {
    (void)user;
    b->heading(b, "Welcome to the probe");
    b->text(b, 0, "A welcome step of the start screen. Agree to mark it done; Back leaves it for later.");
    if (b->button(b, "agree", "I agree", SAR_UI_BUTTON_PRIMARY)) {
        ui->setting_set(ui->ctx, "agreed", "1");
        welcome_set(1);
        ui->open(ui->ctx, NULL);
    }
}
static void home_activated(void *user) { LOG("home item %s activated", (const char *)user); }
static void hold_accepted(void *user) { (void)user; LOG("hold toast accepted"); }
static void hold_dismissed(void *user) { (void)user; LOG("hold toast dismissed"); }
static void drawer(const SarUiBuilder *b, void *user) {
    (void)user;
    b->text(b, SAR_UI_TONE_INFO, "A drawer page, opened by the Y shortcut.");
    sidebar_general(b, NULL);
}
static void start_screen(void) {
    const char *w = getenv("PROBE_UI_WELCOME");
    g_welcome_required = w && !strcmp(w, "required");
    SarUiPage wp = {.size = sizeof wp, .layout = SAR_UI_LAYOUT_CONTENT, .id = "welcome", .title = "Probe welcome", .build = welcome_page, .present = SAR_UI_PRESENT_POPUP};
    LOG("page welcome: %d", ui->page(ui->ctx, &wp));
    SarUiPage dp = {.size = sizeof dp, .layout = SAR_UI_LAYOUT_CONTENT, .id = "drawer", .title = "Probe lobbies", .build = drawer, .present = SAR_UI_PRESENT_DRAWER, .subtitle = "3 open"};
    LOG("page drawer: %d", ui->page(ui->ctx, &dp));
    SarUiHomeItem d = {.size = sizeof d, .kind = SAR_UI_HOME_DOCK, .id = "dock", .title = "Probe", .badge = 2, .page = "main", .icon = {.kind = SAR_UI_ICON_TEXTURE, .texture = g_tex_grad}};
    SarUiHomeItem c = {.size = sizeof c, .kind = SAR_UI_HOME_CARD, .id = "card", .title = "Options", .order = 1, .page = "options", .activate = home_activated, .user = (void *)"card"};
    SarUiHomeItem s = {.size = sizeof s, .kind = SAR_UI_HOME_SHORTCUT, .id = "lobbies", .title = "Lobbies", .badge = SAR_UI_BADGE_DOT, .page = "drawer", .button = SAR_UI_BUTTON_Y};
    LOG("home items: %d %d %d", ui->home_item(ui->ctx, &d), ui->home_item(ui->ctx, &c), ui->home_item(ui->ctx, &s));
    char v[4];
    welcome_set(ui->setting_get(ui->ctx, "agreed", v, sizeof v) && v[0] == '1');
}

static void on_close(void *user) {
    (void)user;
    LOG("ui closed");
}

static int setup(void) {
    if (!ui) return 0;
    const char *f = getenv("PROBE_UI_FAULT");
    g_fault = f ? f : "";
    static uint8_t px[64 * 64 * 4];   // un dégradé : rouge de gauche à droite, bleu de haut en bas
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            uint8_t *p = px + (y * 64 + x) * 4;
            p[0] = (uint8_t)(x * 4), p[1] = 160, p[2] = (uint8_t)(y * 4), p[3] = 255;
        }
    static const uint8_t white[4] = {255, 255, 255, 255};
    g_tex_grad = ui->texture_create(ui->ctx, 64, 64, px, 64 * 4, 0);
    g_tex_white = ui->texture_create(ui->ctx, 1, 1, white, 4, 0);
    LOG("textures: %u %u", g_tex_grad, g_tex_white);
    ui->on_fault(ui->ctx, faulted, NULL);
    LOG("ui table: version %u host %u, mod %s, language %s, port %s", ui->version, ui->host, ui->mod_name, ui->language, ui->port_version);
    SarUiPage p = {.size = sizeof p, .layout = SAR_UI_LAYOUT_CONTENT, .id = "options", .title = "Probe options", .build = options};
    LOG("page options: %d", ui->page(ui->ctx, &p));
    SarUiPage s = {.size = sizeof s, .layout = SAR_UI_LAYOUT_SIDEBAR_CONTENT, .id = "main", .title = "Probe", .title_key = "probe.title", .start_entry = "about"};
    LOG("page main: %d", ui->page(ui->ctx, &s));
    SarUiNavItem n1 = {.size = sizeof n1, .page = "main", .id = "general", .label = "General", .badge = 2, .build = sidebar_general};
    SarUiNavItem n2 = {.size = sizeof n2, .page = "main", .id = "about", .label = "About", .order = 1, .build = sidebar_about};
    LOG("nav: %d %d", ui->nav_item(ui->ctx, &n1), ui->nav_item(ui->ctx, &n2));
    if (getenv("PROBE_UI_ENTRY") && SAR_UI_HAS(ui, SarUiApi, open_entry)) {   // la page « main » ouverte sur cette entrée
        LOG("open_entry refused as it should: %d %d", ui->open_entry(ui->ctx, "main", "nope"), ui->open_entry(ui->ctx, "popup", "general"));
        LOG("open_entry: %d", ui->open_entry(ui->ctx, "main", getenv("PROBE_UI_ENTRY")));
    }
    SarUiPage pp = {.size = sizeof pp, .layout = SAR_UI_LAYOUT_CONTENT, .id = "popup", .title = "Probe popup", .build = popup, .present = SAR_UI_PRESENT_POPUP, .subtitle = "subtitle"};
    LOG("page popup: %d", ui->page(ui->ctx, &pp));
    SarUiPage cp = {.size = sizeof cp, .layout = SAR_UI_LAYOUT_CONTENT, .id = "columns", .title = "Probe columns", .build = columns_page, .present = SAR_UI_PRESENT_POPUP};
    LOG("page columns: %d", ui->page(ui->ctx, &cp));
    // PROBE_UI_POPUP=<page> : cette page en fenêtre surgissante dès le départ (sans la question du départ, qui la cacherait)
    if (getenv("PROBE_UI_POPUP")) LOG("popup %s: %d", getenv("PROBE_UI_POPUP"), ui->popup(ui->ctx, getenv("PROBE_UI_POPUP")));
    SarUiTab t = {.size = sizeof t, .where = SAR_UI_TAB_OVERLAY, .id = "probe", .title = "Probe", .badge = 1, .page = "main", .title_key = "probe.title"};
    LOG("tab: %d", ui->tab(ui->ctx, &t));
    static const char doc[] = "# Probe\nA **document** set with document_set.\n\n- a bullet\n- [a link](https://example.com)\n\nThe end.";
    LOG("document: %d", ui->document_set(ui->ctx, "readme", doc, sizeof doc - 1));
    SarUiToast to = {.size = sizeof to, .tone = SAR_UI_TONE_INFO, .id = "start", .title = "Probe loaded", .text = "Open the menu (F1) for its tab.", .seconds = 10};
    LOG("toast: %d", ui->toast(ui->ctx, &to));
    if (getenv("PROBE_UI_HOLD")) {   // une invitation à répondre pendant la partie : A tenu accepte, B l'écarte
        const char *s = getenv("PROBE_UI_HOLD");
        SarUiToast h = {.size = sizeof h, .tone = SAR_UI_TONE_INFO, .id = "invite", .title = "FoxMcCloud invites you",
                        .text = "Lobby 1, Corneria", .seconds = (float)(atoi(s) > 0 ? atoi(s) : 60), .activate = hold_accepted,
                        .hold_button = SAR_UI_BUTTON_A, .dismiss_button = SAR_UI_BUTTON_B, .dismissed = hold_dismissed};
        LOG("hold toast: %d", ui->toast(ui->ctx, &h));
    }
    static const char *const ans[] = {"Yes", "No"};
    SarUiAsk q = {.size = sizeof q, .style = SAR_UI_BUTTON_PRIMARY, .id = "hello", .title = "Probe question", .text = "Asked with SarUiApi.ask at start, SAR_UI_ASK_SHOW_NOW: shown without opening the menu.", .answers = ans, .n_answers = 2, .answer = answered, .flags = SAR_UI_ASK_SHOW_NOW};
    if (!getenv("PROBE_UI_POPUP")) LOG("ask: %d", ui->ask(ui->ctx, &q));
    ui->on_close(ui->ctx, on_close, NULL);
    char v[8];
    if (ui->setting_get(ui->ctx, "on", v, sizeof v)) g_on = v[0] == '1';
    char dir[512];
    if (ui->data_dir(ui->ctx, dir, sizeof dir)) LOG("data_dir %s", dir);
    LOG("text: %s", ui->text(ui->ctx, "probe.title", "(no catalog)"));
    return 1;
}

SAR_PLUGIN_EXPORT int sar_plugin_init(const SarPluginApi *a, uint32_t version, const char **message) {
    (void)version, (void)message;
    api = a;
    ui = sar_ui_get(a);
    api->log("sar_ui_get: %s", ui ? "table" : "NULL");
    setup();
    return 0;
}

SAR_PLUGIN_EXPORT int sar_ui_init(const SarUiApi *u, uint32_t v, const char **message) {
    (void)message;
    if (u->host == SAR_UI_HOST_LAUNCHER) {   // l'écran de démarrage : pas de sar_plugin_init avant
        ui = u;
        LOG("sar_ui_init in the launcher: version %u", v);
        if (!setup()) return 1;
    } else {
        LOG("sar_ui_init: version %u, same table: %s", v, u == ui ? "yes" : "no");
    }
    start_screen();   // dans le jeu : gardés, pas montrés
    return 0;
}
