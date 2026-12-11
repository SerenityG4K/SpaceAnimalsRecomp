// SpaceAnimalsRecomp plugin extension "ui", version 1: mkw-recomp's runtime/plugin/mkw_ui.h with every name spelled
// Sar instead of Mkw (SAR_ for MKW_, sar_ for mkw_), the same structs, fields, order and rules, so a mod written for
// mkw-recomp's "ui" ports by renaming. sar_plugin.h's SarPluginApi.extension("ui", 1) gives the table.
//
// What this runtime does today (docs/PLUGIN-ABI.md, "UI"); everything else is as described below:
//   - both hosts. The launcher (SAR_UI_HOST_LAUNCHER) loads the plugin/ library of each enabled mod that exports
//     sar_ui_init and calls it with the table; sar_plugin_init is not called there. It closes every plugin's UI
//     (on_close) when the game starts, when the player quits and when a mod is disabled, removed or updated, and
//     calls sar_ui_init again when the game exits or the mod is enabled again. In the game (SAR_UI_HOST_GAME) home
//     items and welcome steps are kept and not shown;
//   - on the start screen: CONTENT and SIDEBAR_CONTENT pages in the launcher's panel, DRAWER pages at the right,
//     POPUP pages in a card over the home; DOCK, CARD and SIDEBAR home items as chips of the top bar, SHORTCUT items
//     above the bottom band (F and X on a keyboard); the Mods page shows Options for a mod that has a page
//     "options"; toasts at the bottom right. Tabs are the in-game menu's: none on the start screen. Canvases are not
//     drawn there (their box stays empty). "core:mods", "core:settings" ("/game", "/graphics", "/controls") and
//     "core:setup" open the launcher's own pages;
//   - the in-game menu (F1) is the overlay: the mods' tabs follow the runtime's own, the Mods tab lists the mods and
//     opens a mod's page "options"; pages, drawers and popups are drawn in the menu's panel and look; questions and
//     toasts over anything, a popup over the game too (the game waits for no input while it shows);
//   - a row's description (desc) is shown under the rows while the row has the focus: the menu's tooltip;
//   - a text row being edited shows the runtime's on-screen keyboard at the bottom of the picture, its keys after the
//     row's flags (digits only for DIGITS, capitals and digits for CODE, letters digits _ - for NAME, else letters,
//     digits, Shift and a page of signs). A controller's directions choose a key and A presses it; Back cancels. The
//     PC's keyboard types at the same time, Enter keeps the text, Esc cancels;
//   - textures (128 per plugin, 1 to 4096 a side, 256 MiB of pixels for all plugins), images, canvases and the
//     TEXTURE and AVATAR icons of cards and list items are drawn. The runtime has no set of NAMED icons yet: a NAMED
//     icon draws nothing, and toasts, tabs and sidebar entries show no icon;
//   - columns are drawn one under another (the menu's column is narrower than 900 units);
//   - callbacks are guarded as described under "Faults" below; the plugin's UI, removed after a fault, shows as "Menu
//     stopped" on the Mods tab.
//
// mkw-recomp's description follows, names renamed.
//
// SpaceAnimalsRecomp plugin extension "ui", version 1: a mod's pages, tabs, home-screen items and toasts, drawn by the runtime
// in its own look. A plugin includes this header instead of sar_plugin.h (it brings it along) and links against
// nothing of SpaceAnimalsRecomp.
//
// How a plugin gets the table (SarUiApi):
//   - in the game: sar_ui_get(api) from sar_plugin_init or later, which asks SarPluginApi.extension("ui", 1). A named
//     extension and not a new SAR_PLUGIN_API_VERSION, so this surface does not depend on the API's number;
//   - in both processes: the optional export sar_ui_init below. The start screen is its own process, before any game:
//     sar_plugin_init is not called there and no game entry exists, which is why the export gets SarUiApi and not
//     SarPluginApi (most of that table could only be NULL there). The start screen loads the library of a mod the
//     player has enabled only when its file exports sar_ui_init; in the game it is called after sar_plugin_init
//     returned 0, with the same table extension("ui", 1) gives.
//
// Declarative: the plugin registers pages, tabs and items by id, and each page has a build callback that only appends
// descriptors (rows, buttons, lists, cards, text, images, a canvas) through SarUiBuilder. The runtime lays them out
// and draws them with its theme, focus, controller, touch and DPI handling; no UI library object crosses the boundary.
// What the player did comes back by id in the next build: a row function returns 1 and updates the value it was
// given, was_activated(id) says a button was pressed. One frame later than an immediate-mode widget would say it,
// and for that: nothing of the plugin runs while the runtime draws, a build that faults leaves nothing half open, and
// the plugin needs no callback per widget whose user pointer could outlive what it points to.
//
// Threads: every SarUiApi entry may be called from any thread, at any time after the table was handed out; the
// runtime copies every string before the call returns. build, a canvas's draw, activate and a question's answer run
// on the runtime's UI thread (the start screen's, the present thread in the game): they must not wait, and they run
// no guest code.
//
// Faults: every callback of a plugin runs guarded (os/garde.h garde_executer). An access violation, an illegal
// instruction or a division by zero inside one ends that callback, removes everything the plugin registered, refuses
// what it registers afterwards until the next start, tells the player once and calls on_fault's callback. Not covered,
// as for an overlay drawing (sar_plugin.h overlay_on_fault): a stack overflow, a wait that never ends, a C++ exception
// that leaves the callback, memory spoiled before the fault, and the plugin's own threads.
//
// Text is UTF-8. Sizes (spacer, image, canvas) are in units of a picture 1080 lines high: the runtime scales them
// (SarUiBuilder.scale).
//
// The look is the runtime's and will change: what a descriptor names is what it means (a heading, a toggle, a dock
// entry, a drawer, a tone), not how it is drawn. Widths, the home's tiles, the dock, the hint bar's buttons and the
// sizes quoted below describe today's look; a later one may place and size them otherwise and keeps every entry of
// version 1 working. A plugin that needs exact pixels draws them in a canvas.
//
// Languages: a mod ships its texts as catalogs and the runtime picks the text, so no table of translations is
// compiled into a plugin and a translator edits a file. (Added within version 1: SAR_UI_HAS(ui, SarUiApi, text).)
//   - the files: <mod folder>/i18n/<lang>.json beside mod.json and plugin/, one per language, <lang> spelled exactly
//     as the runtime's menu languages: en ja fr de it es nl pt pt-BR ru zh-Hans zh-Hant ko es-419 ca gl eu pl tr uk th
//     vi id ar hi (pt is Portugal's Portuguese, es Spain's Spanish, es-419 Latin America's). A file of another name
//     is never read;
//   - a file: one flat JSON object of strings, UTF-8 (a byte order mark is accepted), the usual JSON escapes:
//         { "ghosts.title": "Ghosts", "ghosts.saved": "{n} saved" }
//     A key is 1 to 63 of letters, digits and . _ - : / (an id's rule). A text is up to 4095 bytes; "" means "not
//     translated". A file is at most 1 MiB and 8192 entries, and the files of one mod the runtime holds at once (the
//     languages the player went through since the plugin's UI opened) 4 MiB. gettext .po is not read: the runtime's
//     own .po files are compiled into it by its build and it has no parser for them, and one bounded format means one
//     set of rules; a .po turns into such a file with a few lines of script;
//   - which text: the menu language of the moment a text is asked for (it follows the player changing it in the
//     start screen or in the game, with nothing for the plugin to do), then that language's base when its code has
//     a region or a script ("pt-BR" -> pt.json, "es-419" -> es.json, "zh-Hant" -> zh.json), then en.json, then the
//     fallback the plugin passes: keep the English there, or in en.json and pass NULL or the key;
//   - when: a file is read the first time a text is asked for in its language, once per opening of the plugin's UI
//     (so a file edited on disk shows after the mod was turned off and on, or at the next start). A file that is not
//     such an object (the log names the line), too large, or unreadable is ignored as a whole and logged once; an
//     entry that breaks a rule above is left out, counted in one log line;
//   - where a key goes: SarUiApi.text and format from any thread, SarUiBuilder.tr and trf in a build, and the
//     *_key field of a page, a sidebar entry, a tab and a home item, whose title the runtime then reads again in
//     every language it draws in. No function reads a key out of an ordinary text: there is no "@key" inside a
//     string, so what a player typed is never looked up. A toast and a question are worded when they are sent:
//     pass them text's or format's result;
//   - {name} in a text is a place for a value (format, trf). Plurals are the mod's: two keys ("ghosts.one",
//     "ghosts.other") and its own choice between them;
//   - Arabic, Hindi, Thai: write them as plain Unicode, in logical order (the order they are typed), NFC: no
//     Arabic Presentation Forms, no characters of a private-use area, no direction marks added to turn a line
//     around. The host joins letters, builds syllables and orders each line: a text holding Arabic letters is laid
//     out right to left even when it starts with Latin ("StarFoxMP: ...", "{n}/{max} ..."). The start screen shapes
//     with DirectWrite or Pango. The in-game menu draws Arabic, Devanagari, Thai, Chinese, Japanese and Korean with
//     the system's fonts and joins Arabic itself; it has no shaping engine, so a Devanagari consonant cluster shows
//     its virama (क्ष as क, virama, ष) where the start screen draws one shape;
// i18n(ctx, key) is something else: the runtime's own text for a key of its catalog ("back", "ok"...), in the menu
// language (any of the 25 above), where a plugin wants the exact wording of the runtime. SarUiBuilder.language names the menu language for what a catalog cannot do.
//
// Limits (a call past one is refused and logged, never fatal): ids 1 to 63 of letters, digits and . _ - : /; a
// title 127 bytes, a subtitle or toast text 255, a builder string 1023 (longer text is cut at a character). Per
// plugin 32 pages, 48 sidebar entries, 4 tabs, 8 home items, 4 toasts shown at once (a fifth replaces the oldest),
// 2 welcome steps, 2 questions waiting (SarUiApi.ask) and 4 documents of 256 KiB each. Per build 512 descriptors and
// 64 KiB of text, 64 choices in a row, 4 actions in a list item, 4 answers to a question, 8 canvases; a canvas 32768
// vertices, 98304 indices and 256 commands per frame. A catalog's limits are under "Languages" above; format and trf
// look at 16 names and give at most 1023 bytes (trf) or what the plugin's buffer holds (format).
//
// Growing: the two tables and every struct carry their size and only grow at their end. Everything below the line
// "added within version 1" of a table came after the first runtime with this header was built: test it with
// SAR_UI_HAS before calling it when the plugin must also run on that first runtime.
#ifndef SAR_UI_H
#define SAR_UI_H

#include "sar_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAR_UI_EXT_NAME "ui"
#define SAR_UI_VERSION 1

// ---- from mkw_plugin.h, which sar_plugin.h does not carry: a canvas's triangles and a text row's flags
#ifndef SAR_DRAW_LIST_DEFINED
#define SAR_DRAW_LIST_DEFINED
typedef struct SarDrawVert {
    float x, y;             // pixels of the picture, origin top left
    float u, v;             // 0..1 in the command's texture
    uint32_t col;           // the bytes R, G, B, A in memory (0xAABBGGRR as a number); straight alpha
} SarDrawVert;
typedef struct SarDrawCmd {
    float clip[4];          // x0, y0, x1, y1 in pixels: nothing is drawn outside
    uint32_t texture;       // texture_create's handle. Every command has one: plain colour samples a white texel
    uint32_t vtx_offset;    // added to each index
    uint32_t idx_offset;    // the first index, in SarDrawList.idx
    uint32_t idx_count;     // a multiple of 3
} SarDrawCmd;
typedef struct SarDrawList {
    const SarDrawVert *vtx;
    const uint16_t *idx;
    const SarDrawCmd *cmd;  // drawn in order
    uint32_t n_vtx, n_idx, n_cmd;
} SarDrawList;
#endif
enum {   // a text row's flags (row_text), with SAR_INPUT_NAME and SAR_INPUT_CODE below
    SAR_INPUT_PASSWORD = 1,   // shown as dots
    SAR_INPUT_DIGITS = 2,     // only 0-9 accepted
};

// 1 when the runtime's table (a const SarUiApi * or a const SarUiBuilder *) has the entry: its size reaches it.
// SAR_UI_HAS(ui, SarUiApi, data_dir), SAR_UI_HAS(b, SarUiBuilder, ask).
#define SAR_UI_HAS(table, type, entry) ((table)->size >= offsetof(type, entry) + sizeof((table)->entry))

enum { SAR_UI_HOST_LAUNCHER = 1, SAR_UI_HOST_GAME = 2 };   // SarUiApi.host: the start screen's process, the game's

enum {   // what a registration is: SarUiApi.remove's kind
    SAR_UI_ANY,         // remove: whatever has the id
    SAR_UI_PAGE,
    SAR_UI_NAV_ITEM,    // id "page/entry" for remove
    SAR_UI_TAB,
    SAR_UI_HOME_ITEM,
    SAR_UI_TOAST,
    SAR_UI_WELCOME,     // SarUiApi.welcome
    SAR_UI_ASK,         // SarUiApi.ask: a question still waiting or shown goes without an answer
    SAR_UI_DOCUMENT,    // SarUiApi.document_set
};

enum { SAR_UI_TONE_NORMAL, SAR_UI_TONE_DIM, SAR_UI_TONE_INFO, SAR_UI_TONE_OK, SAR_UI_TONE_WARN, SAR_UI_TONE_ERROR };

enum {   // flags of a registration
    SAR_UI_DISABLED = 1,   // shown greyed out, not activated
    SAR_UI_BUSY = 2,       // shown with the runtime's spinner
    SAR_UI_HIDDEN = 4,     // registered but not shown: cheaper to flip than remove and register again
};

// An icon, wherever one is taken (a sidebar entry, a tab, a home item, a toast, a card, a list item):
//   NAMED    an icon of the runtime's set by name ("people", "gear"...); an unknown name draws no icon;
//   TEXTURE  texture_create's handle, drawn square with slightly rounded corners;
//   AVATAR   a person: a disc in a colour picked from name with name's first letter on it, and texture (when it is
//            not 0 and still alive) drawn round over the disc. name NULL or "": a plain disc.
// A texture the runtime cannot resolve (destroyed, not uploaded yet) draws as if it were 0.
enum { SAR_UI_ICON_NONE, SAR_UI_ICON_NAMED, SAR_UI_ICON_TEXTURE, SAR_UI_ICON_AVATAR };
typedef struct SarUiIcon {
    uint32_t kind;        // SAR_UI_ICON_*
    uint32_t texture;     // TEXTURE, AVATAR: texture_create's handle
    const char *name;     // NAMED: the icon's name; AVATAR: the person's name
} SarUiIcon;

enum { SAR_UI_BADGE_NONE = 0, SAR_UI_BADGE_DOT = -1 };   // a badge: a count above 0, a dot, or none

struct SarUiBuilder;
typedef void (*SarUiBuildFn)(const struct SarUiBuilder *b, void *user);

// ---- registrations. Each starts with size (sizeof of the plugin's struct: the runtime reads what is below it) and is
// set again with the same id to change it (a badge's count, a title, HIDDEN): the runtime keeps a copy.

enum {
    SAR_UI_LAYOUT_CONTENT = 1,           // one scrolling column: build's descriptors
    SAR_UI_LAYOUT_SIDEBAR_CONTENT = 2,   // [sidebar | content]: the page's nav items on the left, the selected one's
                                         // descriptors on the right; build may be NULL
};
// How a page comes on screen when the runtime opens it (SarUiApi.open, a home item, a shortcut, a toast, a welcome
// step, Mods > the mod > Options), set by the page itself and not by whoever opens it. Added within version 1: a
// runtime from before it opens every page as PAGE, so a DRAWER page must also read well full width.
//   PAGE    over the page shown, full width, under the runtime's header with the title, Back to the page under it
//           (in the game: over the overlay's tab, its title where the tab's content starts);
//   DRAWER  a panel from the right over whatever is on screen (the home, a page; in the game the overlay's tab or the
//           page over it), which stays drawn, dimmed, beside it: a header (icon, title, and subtitle muted at its
//           right: "5 of 8 saved"), a rule, the content scrolling under it and the panel's own hints at its bottom
//           (Back, OK). While it is open it has the focus and every button and the pointer: what is under it takes no
//           input. Back (B, Esc, a click beside the panel) closes it and gives the focus back to what is under it,
//           where it was; so does SarUiApi.open(ctx, NULL). One drawer at a time: a DRAWER page opened while one is up
//           takes its place, and a PAGE opened from a drawer (a button of it naming "core:settings") closes the
//           drawer first. The content is drawn by the same widgets as a full page, in a narrower column (a panel
//           760 units wide, its column about 650, of a picture 1080 lines high): a CONTENT page's build in one
//           scrolling column; a SIDEBAR_CONTENT page shows no sidebar there, only its own build and then its first
//           entry that is not HIDDEN. The page is read again from the registry each frame, so registering it again
//           changes its header at once (a subtitle's count).
//   POPUP   (added within version 1, later: only with SAR_UI_HAS(ui, SarUiApi, popup); a runtime from before it
//           refuses the page) a card centred over whatever is on screen (the home, a page, a drawer; in the game the
//           overlay or the game itself), dimmed behind it: a header as DRAWER's (icon, title, subtitle), the content
//           scrolling under it in a column about 720 units wide, as tall as the content up to 85 % of the picture,
//           and the card's own hints (Back, OK). It has the focus and every input while open. Back (B, Esc, a click
//           outside the card) or SarUiApi.popup(ctx, NULL) closes it and gives the focus back where it was. One popup
//           at a time (of any mod): a second takes its place. A PAGE opened from it ("core:settings") closes it
//           first; a DRAWER opened from it closes it too. A SIDEBAR_CONTENT page shows no sidebar there, as in a
//           drawer: its own build, then its start_entry (or its first entry that is not HIDDEN).
enum { SAR_UI_PRESENT_PAGE = 0, SAR_UI_PRESENT_DRAWER = 1, SAR_UI_PRESENT_POPUP = 2 };

// A page: the mod's Options page (the runtime opens the plugin's page with the id "options" from Mods > the mod >
// Options), a tab's content, or a page another one opens (SarUiApi.open). An id must not start with "core:".
typedef struct SarUiPage {
    uint32_t size, layout;      // SAR_UI_LAYOUT_*
    const char *id, *title;
    SarUiBuildFn build;         // CONTENT: the page. SIDEBAR_CONTENT: optional, drawn above the selected entry's
    void *user;
    uint32_t flags, pad;        // SAR_UI_*
    // ---- added within version 1 (read when size reaches it)
    const char *title_key;      // NULL, or the key of the title in the mod's catalogs (see "Languages"): the runtime
                                // shows that text in the menu language of each frame, and title when no catalog has it
    // ---- added within version 1, later (read when size reaches present; a smaller struct is a PAGE)
    uint32_t present;           // SAR_UI_PRESENT_*: how SarUiApi.open, a home item, a shortcut or a toast shows it.
                                // Another value is refused. A tab's page is drawn in its tab whatever this says
    uint32_t pad2;
    SarUiIcon icon;             // DRAWER: the icon before the title in its header (NONE: the runtime's own)
    const char *subtitle, *subtitle_key;   // DRAWER: the muted text at the header's right ("5 of 8 saved"), at most
                                           // 255 bytes; subtitle_key as title_key, for subtitle. NULL: none
    // ---- added within version 1, later (read when size reaches it; a smaller struct starts on the first entry).
    // Came with SarUiApi.popup: a runtime with that entry reads this field, one without it ignores the field and
    // still takes the page.
    const char *start_entry;    // SIDEBAR_CONTENT: the id of the entry selected when the page comes on screen
                                // (also in a drawer or a popup); NULL, unknown or HIDDEN: the first not HIDDEN
} SarUiPage;

// An entry of a SIDEBAR_CONTENT page's sidebar, with the content shown while it is selected. The page must be
// registered first (else the entry is refused) and goes with its entries when it is removed. Entries are shown only
// by a SIDEBAR_CONTENT page: those of a CONTENT page are accepted and kept (the page may change its layout by being
// registered again) but not drawn.
typedef struct SarUiNavItem {
    uint32_t size, flags;       // SAR_UI_*
    const char *page;           // the page's id
    const char *id, *label;     // id: unique in its page
    SarUiIcon icon;
    int32_t badge, order;       // order: ascending among the page's entries; equal ones in registration order
    SarUiBuildFn build;
    void *user;
    // ---- added within version 1
    const char *label_key;      // as SarUiPage.title_key, for label
} SarUiNavItem;

enum { SAR_UI_TAB_OVERLAY = 1 };   // SarUiTab.where: the in-game overlay's tab row (0 means the same)
// A tab ("Replays"). Its content is a page of the plugin's (page) or, with page NULL, build's descriptors in a
// CONTENT layout. The page may be of either layout (a SIDEBAR_CONTENT page shows its sidebar inside the tab) and may
// be registered after the tab: until it is there the tab shows nothing.
typedef struct SarUiTab {
    uint32_t size, where;       // SAR_UI_TAB_*
    const char *id, *title;
    SarUiIcon icon;
    int32_t badge, order;       // order: among the mods' tabs; the runtime's own tabs keep their places
    uint32_t flags, pad;
    const char *page;
    SarUiBuildFn build;
    void *user;
    // ---- added within version 1
    const char *title_key;      // as SarUiPage.title_key; a tab needs title or title_key
} SarUiTab;

enum { SAR_UI_HOME_DOCK = 1, SAR_UI_HOME_CARD = 2, SAR_UI_HOME_SIDEBAR = 3, SAR_UI_HOME_SHORTCUT = 4 };
// A controller button a SHORTCUT home item (Y or X) or a toast (any) answers to. Not the style of a button
// (SAR_UI_BUTTON_NORMAL ...), whose enum shares the prefix. Y and X are the top and left face buttons; on a keyboard
// Y is F and X is X, the keys the runtime's own hints name for those buttons. A and B (added within version 1, later)
// are the buttons the player set for OK and Back, wherever they are on the controller.
enum { SAR_UI_BUTTON_NONE = 0, SAR_UI_BUTTON_Y = 1, SAR_UI_BUTTON_X = 2, SAR_UI_BUTTON_A = 3, SAR_UI_BUTTON_B = 4 };
// Something on the home screen: an icon in the dock, a card, an entry of the side panel ("Replays" with a count), or
// a shortcut (added within version 1: a runtime from before it refuses that kind, so register a DOCK item instead
// when home_item returns 0 for it).
// Activated, the runtime opens page (a page of the plugin's, shown as that page's SarUiPage.present says: a DRAWER
// page as the drawer over the home) when it is set, then calls activate when it is set.
// The badge: each shows the count (99+ past 99) or the dot.
// A CARD shows as a chip of the top bar, before the SIDEBAR entries (its subtitle is not drawn there): the home's tiles
// are always the runtime's three (Play, Get Mods, Game files).
// A SHORTCUT is a hint of the home screen's hint bar at the bottom: button's glyph (as the controller in use draws it,
// or the key on a keyboard), the title and the badge, at the left of the runtime's own hints (Back, OK), in order.
// Pressing that button on the home screen while nothing is over it (no page, drawer, question or keyboard), or a
// click or a tap on the hint, activates it as any home item. The runtime uses neither Y nor X on its home screen.
// Of two shortcuts with the same button the first in order has it; the other is shown without a glyph and is
// activated only by a click or a tap. button NONE: the same, a hint for the pointer only. DISABLED: shown, not
// activated. A shortcut needs a title (or title_key); its icon, subtitle and tone are not shown.
// The in-game overlay has no home screen and shows no DOCK, CARD or SIDEBAR item. It shows the SHORTCUT items in the
// same way (added within version 1, later: a runtime from before shows none), in its bottom hint bar while it is open,
// at the left of its own hints, the badge as a count after the title ("Friends (3)"). Y (F on a keyboard) or X, a
// click or a tap activates one while nothing is over the overlay (drawer, popup, question, text entry); a button the
// player gave to OK or Back keeps that role there and reaches no shortcut. The page opens over the overlay: a DRAWER
// page as the drawer at the right, any other page as a POPUP; "core:mods" shows the overlay's Mods tab.
typedef struct SarUiHomeItem {
    uint32_t size, kind;        // SAR_UI_HOME_*
    const char *id, *title, *subtitle;
    SarUiIcon icon;
    int32_t badge, order;
    uint32_t flags, tone;       // SAR_UI_*; SAR_UI_TONE_* of the badge and the subtitle
    const char *page;
    void (*activate)(void *user);
    void *user;
    // ---- added within version 1
    const char *title_key, *subtitle_key;   // as SarUiPage.title_key, for title and for subtitle
    // ---- added within version 1, later (read when size reaches it; a smaller struct has none)
    uint32_t button;            // SHORTCUT: SAR_UI_BUTTON_NONE, _Y or _X; another value is refused. Other kinds: not read
} SarUiHomeItem;

// A toast. One with the id of a toast still shown replaces it in place (a download's progress, an item that changed);
// id NULL: every call is a new toast. The runtime removes it after seconds (0: its default).
// A toast with page or activate can be pressed while its card shows: a tap or a click on the card, or the button the
// card names (View / Select / -, F2 on a keyboard). Pressed, the card goes, the runtime opens page (a page of the
// plugin's, or "core:..." as SarUiApi.open) when it is set, then calls activate when it is set; a toast that timed
// out or was removed (SarUiApi.remove) is not pressed any more. In the game the controller and the pointer are the
// game's while the overlay is closed: a toast is then only shown, and can be pressed once the player opened the
// overlay while its card is still there (give such a toast the seconds for that).
// A toast to answer during play (added within version 1, later: read when size reaches dismissed; a runtime from
// before shows it as above, so keep a way of your own there): hold_button and dismiss_button (SAR_UI_BUTTON_*: A, B,
// Y or X, by position as the player's OK and Back are set; NONE: none) let the player answer it without opening the
// overlay. While the overlay is closed, the newest toast that has one of them takes those buttons from the game: the
// game does not see them (the rest of the controller stays the game's), and the card shows their glyphs with the
// runtime's words ("Hold to accept", "Dismiss"), a ring filling around the first while it is held. A hold counts only
// when it starts while the card is there (a button already down when the toast came is not one). Released early,
// the ring drains back. Full after hold_seconds (0: one second; 0.3 to 5), the toast is pressed as above (page, then
// activate) and the card goes; the button stays away from the game until it is released. A press of dismiss_button
// removes the card and calls dismissed. The overlay open, on the start screen, or with only a keyboard: the card is
// pressed as any toast (its button, a click), and its dismiss_button is not taken.
// dismissed(user), when set, is called once, guarded, on the host's thread, when the toast goes without being
// pressed: dismiss_button, its seconds ran out, SarUiApi.remove, or a fifth toast of the plugin replaced it (a toast
// set again with its id is changed in place, not dismissed; nothing is called for a plugin that faulted).
typedef struct SarUiToast {
    uint32_t size, tone;        // SAR_UI_TONE_*
    const char *id, *title, *text;
    SarUiIcon icon;
    float seconds;
    uint32_t pad;
    const char *page;           // pressed: as a home item
    void (*activate)(void *user);
    void *user;
    // ---- added within version 1, later (read when size reaches dismissed; a smaller struct has none)
    uint32_t hold_button;       // SAR_UI_BUTTON_* held to press it during play; NONE: none
    float hold_seconds;         // 0: 1 s
    uint32_t dismiss_button;    // SAR_UI_BUTTON_* that dismisses it during play; NONE: none
    uint32_t reserved;          // 0
    void (*dismissed)(void *user);
} SarUiToast;

// A step of the start screen's welcome: a page of the plugin's the start screen opens by itself, for what must be
// settled before the player plays (a consent, a sign-in). Register it in sar_ui_init: the start screen decides what
// it shows first right after that call. While the step is not DONE:
//   - REQUIRED: the start screen opens page over the home at every start (once the game files are set up) and
//     whenever the player presses Play, instead of starting the game; a start that would skip the start screen
//     (Steam's Big Picture, SAR_START_SCREEN) shows it. The player can always leave the page (Back) and reach the rest
//     of the start screen, the Mods page included: only Play waits;
//   - not REQUIRED: the start screen opens page over the home once per player profile (the runtime remembers that it
//     did, in the mod's settings file under the key "sar.welcome.<id>"), and never holds Play.
// The plugin says when the step is done by setting it again with DONE (or removing it): the runtime keeps no answer
// of its own, so the plugin decides per player (SarUiBuilder.profile_name, setting_get) and may take DONE back (a
// server asked for the consent again). Steps are shown in order, one at a time; the page stays open when its step
// becomes DONE: close it with SarUiApi.open(ctx, NULL). In the game a welcome is kept and not shown.
enum { SAR_UI_WELCOME_REQUIRED = 1, SAR_UI_WELCOME_DONE = 2 };
typedef struct SarUiWelcome {
    uint32_t size, flags;       // SAR_UI_WELCOME_*
    const char *id;
    const char *page;           // the page of the plugin's to show; it may be registered after the step
    int32_t order;              // ascending among every mod's steps
    uint32_t pad;
} SarUiWelcome;

// A question asked from any thread, over whatever the player is looking at (a modal card): title, text, 1 to 4
// answers as buttons and the runtime's Cancel under them. answer(user, id, i) runs once on the UI thread, guarded: i
// is the answer's index, or -1 when the player dismissed the question (Cancel, Back). One question shows at a time;
// asked again with the id of one still waiting or shown, it replaces that one. It goes without an answer when the
// plugin removes it (SarUiApi.remove, SAR_UI_ASK), when its UI closes and when the host ends. In the game it shows
// while the overlay is open and waits while it is closed, unless it has SAR_UI_ASK_SHOW_NOW. For a question that
// belongs to a page prefer SarUiBuilder.ask, which needs no callback.
enum {   // SarUiAsk.flags
    // In the game: shown at once. While the game has the screen the runtime brings its overlay up for the question
    // alone, as for SarUiApi.popup (the game waits as with the menu), and takes it down once the player answered or
    // dismissed it, so they are back in the game. For what must be settled before going on (a first-run prompt), not
    // for what can wait for the player to open the overlay. The start screen shows every question at once already.
    SAR_UI_ASK_SHOW_NOW = 1,
};
typedef struct SarUiAsk {
    uint32_t size, style;       // SAR_UI_BUTTON_* of the first answer (DANGER for "Delete")
    const char *id, *title, *text;
    const char *const *answers;
    uint32_t n_answers, pad;
    void (*answer)(void *user, const char *id, int32_t answer);
    void *user;
    // ---- added within version 1, later (read when size reaches it). A runtime from before it reads a smaller
    // struct: the question then waits for the overlay as above.
    uint32_t flags;             // SAR_UI_ASK_*
    uint32_t pad2;
} SarUiAsk;

// ---- a canvas: a box of a page the plugin fills with its own triangles (a camera picture, a chart), for what the
// descriptors cannot say. draw runs each frame the box is on screen, guarded as every callback.
typedef struct SarUiCanvas {
    uint32_t size;
    float width, height;    // the box, in pixels; the origin is its top left
    float scale;            // the runtime's UI scale: 1 at 1080 lines
    float dt;               // seconds since this canvas's last frame, 0.0001 to 0.1
    // Draws the lists in order (SarOverlay.triangles's layout and rules: the runtime copies them before it returns, a
    // command that reaches outside its list or names no texture of the plugin's is left out). Coordinates are the
    // box's; nothing is drawn outside it whatever a command's clip says.
    void (*triangles)(const struct SarUiCanvas *c, const SarDrawList *lists, int n);
} SarUiCanvas;
typedef void (*SarUiDrawFn)(const SarUiCanvas *c, void *user);

enum { SAR_UI_BUTTON_NORMAL, SAR_UI_BUTTON_PRIMARY, SAR_UI_BUTTON_DANGER };   // button's style

// More flags of a text row, beside sar_plugin.h's SAR_INPUT_PASSWORD (1) and SAR_INPUT_DIGITS (2): what the
// on-screen keyboard offers and what the runtime lets into the plugin's buffer.
enum {
    SAR_INPUT_NAME = 4,   // a name: A-Z a-z 0-9 _ -
    SAR_INPUT_CODE = 8,   // a code: A-Z 0-9, letters typed in lower case become capitals
};

// The rules of row_text2's field, beyond its flags.
typedef struct SarUiTextRule {
    uint32_t size, flags;       // SAR_INPUT_*
    int32_t min_chars;          // the keyboard's OK waits for this many characters; 0: none (an empty text is always
                                // accepted when min_chars is 0)
    int32_t max_chars;          // the keyboard takes no more; 0: as many as buf holds
    const char *rule;           // a line the keyboard shows beside the title ("3 to 16 letters, digits, _ and -")
} SarUiTextRule;

// An item of a list for list_item2: what list_item takes, plus a second line, a tone and flags.
typedef struct SarUiListItem {
    uint32_t size, flags;       // SAR_UI_DISABLED, SAR_UI_BUSY (the runtime's spinner in the icon's place)
    const char *id, *title;
    const char *detail;         // at the right ("Saved", "1:02.3")
    const char *subtitle;       // a second line under the title, muted; NULL: none
    SarUiIcon icon;             // AVATAR for a person
    int32_t badge;
    uint32_t tone;              // SAR_UI_TONE_* of detail, and of the state dot on the icon (NORMAL: no dot, detail
                                // in the runtime's usual colour; DIM: no dot, detail muted)
    const char *const *actions;
    int32_t n_actions;
    uint32_t pad;
} SarUiListItem;

// A column of SarUiBuilder.column: its share of the width, how its descriptors line up, and what is drawn under it.
enum { SAR_UI_ALIGN_START = 0, SAR_UI_ALIGN_CENTER = 1 };   // SarUiColumn.align
// SarUiColumn.flags. DARK: its background is dark, so its descriptors take the dark theme's colours (texts,
// headings, rows, outlines), whatever the player's theme; the accent and the primary buttons stay as they are.
enum { SAR_UI_COLUMN_DARK = 1 };
typedef struct SarUiColumn {
    uint32_t size;              // sizeof(SarUiColumn) of the plugin
    float weight;               // its share of the width, against the other columns' (0: 1)
    uint32_t align;             // SAR_UI_ALIGN_*: of its texts, headings, buttons, images and canvases
    float inset;                // room between the column's box and its descriptors, in units (0 to 120)
    SarUiDrawFn background;     // may be NULL: a canvas under the column, over its whole box (as tall as the tallest
    void *user;                 // column), drawn with user; a background counts as one of the build's canvases
    uint32_t flags;             // SAR_UI_COLUMN_*
} SarUiColumn;

// ---- the builder: what build gets. Valid during that call only, on its thread; every entry takes b back. The calls
// are the page top to bottom. An id names a descriptor for the player's input: unique within one build (list items
// too), stable between builds. A row function returns 1 in the build after the player changed its row and has then
// written the new value where the plugin's current one was; the plugin stores it (SarUiApi.setting_set) or acts on it.
typedef struct SarUiBuilder {
    uint32_t size;          // sizeof(SarUiBuilder) of the runtime: an entry is there when its offset is below size
    uint32_t host;          // SAR_UI_HOST_*
    float scale;            // the UI scale: 1 at 1080 lines (the runtime applies it; here for a canvas's textures)
    int32_t opened;         // 1 in the first build after the page, tab or entry came on screen, else 0
    const char *language;       // the menu language now ("en", "pt-BR"...)
    const char *profile_name;   // the player now (the start screen's Profiles page may change it between builds)

    // -- text and layout
    void (*section)(const struct SarUiBuilder *b, const char *title);            // a group heading
    void (*text)(const struct SarUiBuilder *b, uint32_t tone, const char *text); // a paragraph, wrapped; '\n' breaks
    void (*busy)(const struct SarUiBuilder *b, const char *text);                // the runtime's spinner and text
    void (*spacer)(const struct SarUiBuilder *b, float height);
    void (*image)(const struct SarUiBuilder *b, uint32_t texture, float width, float height);
    // on != 0: what follows is greyed out and inert, until disabled(b, 0) or the build's end. Not nested.
    void (*disabled)(const struct SarUiBuilder *b, int on);

    // -- rows: label left, value right, desc (may be NULL) in the description pane
    int (*row_toggle)(const struct SarUiBuilder *b, const char *id, const char *label, const char *desc, int *on);
    // One of n names (1 to 64); *current its index (out of range: none shown).
    int (*row_choice)(const struct SarUiBuilder *b, const char *id, const char *label, const char *desc,
                      const char *const *names, int n, int *current);
    // *value in lo..hi by step, shown with fmt (printf with one double conversion, "%.0f %%"; NULL: "%g").
    int (*row_range)(const struct SarUiBuilder *b, const char *id, const char *label, const char *desc, double lo,
                     double hi, double step, const char *fmt, double *value);
    // A one-line text: buf (cap bytes with the NUL, at most 256) holds the current text and gets the player's when
    // they leave the field. flags: SAR_INPUT_* (PASSWORD, DIGITS, NAME, CODE). hint shows while it is empty. The
    // keyboard takes cap - 1 characters at most, and what does not fit buf's bytes is cut at a whole character.
    int (*row_text)(const struct SarUiBuilder *b, const char *id, const char *label, const char *hint, char *buf,
                    int cap, uint32_t flags);
    // A row that does something: value (may be NULL) is shown at its right ("Signed in as ..."). 1: pressed.
    int (*row_action)(const struct SarUiBuilder *b, const char *id, const char *label, const char *value,
                      const char *desc);

    // -- other widgets
    int (*button)(const struct SarUiBuilder *b, const char *id, const char *label, uint32_t style);   // 1: pressed
    // A card: title, text, an icon (may be NULL), coloured by tone. 1: pressed.
    int (*card)(const struct SarUiBuilder *b, const char *id, const char *title, const char *text,
                const SarUiIcon *icon, uint32_t tone);
    // A list (ghosts, replays, saves): list_item calls between the two. empty_text shows when there is none.
    // list_item returns 0, 1 when the item itself was pressed, 2 + i when its action i (0 to 3) was. Not nested.
    void (*list_begin)(const struct SarUiBuilder *b, const char *id, const char *empty_text);
    int (*list_item)(const struct SarUiBuilder *b, const char *id, const char *title, const char *detail,
                     const SarUiIcon *icon, int32_t badge, const char *const *actions, int n_actions);
    void (*list_end)(const struct SarUiBuilder *b);
    // The box of SarUiCanvas above, width x height units (width 0: the page's width).
    void (*canvas)(const struct SarUiBuilder *b, const char *id, float width, float height, SarUiDrawFn draw,
                   void *user);
    // 1 when the descriptor with this id was pressed since the last build (what button and row_action return).
    int (*was_activated)(const struct SarUiBuilder *b, const char *id);

    // ---- added within version 1 (SAR_UI_HAS(b, SarUiBuilder, entry))
    // list_item with SarUiListItem's extras (an avatar, a second line, a tone); the same return values.
    int (*list_item2)(const struct SarUiBuilder *b, const SarUiListItem *item);
    // row_text with a rule (may be NULL: as row_text with flags 0).
    int (*row_text2)(const struct SarUiBuilder *b, const char *id, const char *label, const char *hint, char *buf,
                     int cap, const SarUiTextRule *rule);
    // A bar that shows how far something is, or how loud: label left, the bar, text ("3 of 12"; NULL: the
    // runtime's "42 %"; "": none, the bar alone, since open_entry came) at its right, the bar shortened to leave the
    // text its width, coloured by tone (NORMAL: the accent). fraction 0 to 1; below 0 (or not a number):
    // the runtime's spinner instead of a bar, for work whose end is not known. A shown page is built every frame, so
    // a level meter only needs its current value here.
    void (*progress)(const struct SarUiBuilder *b, const char *label, float fraction, const char *text,
                     uint32_t tone);
    // A question over the page (a modal card): title, text, 1 to 4 answers as buttons (style: SAR_UI_BUTTON_* of the
    // first, DANGER for "Delete") and the runtime's Cancel under them, where the focus starts. Call it in every build
    // while the question stands: it returns 0 while the player has not answered, 1 + i in the one build after they
    // pressed answer i, -1 in the one build after they dismissed it (Cancel, Back). A build that no longer calls it
    // takes the question away. One question shows at a time: the first of a build.
    int (*ask)(const struct SarUiBuilder *b, const char *id, const char *title, const char *text,
               const char *const *answers, int n, uint32_t style);
    // The document doc_id (SarUiApi.document_set) at this place of the page, as long as it is: the page scrolls
    // through it, a controller's directions move down it block by block. Nothing is shown while no such document is
    // set.
    void (*document)(const struct SarUiBuilder *b, const char *doc_id);
    // SarUiApi.text for the plugin whose build this is: the text of key in the mod's catalogs in the menu language
    // (see "Languages" at the top), or fallback as it was passed (NULL too) when no catalog has it. Pass the result
    // where a descriptor takes a text: b->button(b, "watch", b->tr(b, "replay.watch", "Watch"), SAR_UI_BUTTON_PRIMARY).
    const char *(*tr)(const struct SarUiBuilder *b, const char *key, const char *fallback);
    // tr with every {name} of the text that is one of the n names replaced by its value, as SarUiApi.format: the
    // result (at most 1023 bytes, cut at a character) is the build's, valid until build returns.
    //     const char *names[] = {"n"}, *values[] = {count};
    //     b->text(b, SAR_UI_TONE_DIM, b->trf(b, "ghosts.saved", "{n} saved", names, values, 1));
    const char *(*trf)(const struct SarUiBuilder *b, const char *key, const char *fallback, const char *const *names,
                       const char *const *values, int n);

    // ---- added within version 1, later (SAR_UI_HAS(b, SarUiBuilder, column); columns_end and heading with it)
    // Columns side by side: each column call starts the next one (c NULL: SarUiColumn's defaults), the descriptors
    // after it go into it, until the next column, columns_end or the build's end. At most 4: a fifth is left out and
    // what follows it stays in the fourth. A column inside a list ends the list. Where the page's content is
    // narrower than 900 units (a drawer, a narrow window) the columns are one under another, each the whole width.
    // A popup (SarUiApi.popup) whose page has columns is wider: 1280 units, as the stage allows.
    void (*column)(const struct SarUiBuilder *b, const SarUiColumn *c);
    void (*columns_end)(const struct SarUiBuilder *b);   // the whole width again; nothing without columns
    // A heading line, larger than section's (a title's size, no rule under it), wrapped; centred in a column whose
    // align is SAR_UI_ALIGN_CENTER.
    void (*heading)(const struct SarUiBuilder *b, const char *text);
} SarUiBuilder;

// ---- the table. Every entry takes ctx back: the plugin it is, so the runtime needs no table per plugin.
typedef struct SarUiApi {
    uint32_t size;          // sizeof(SarUiApi) of the runtime: an entry is there when its offset is below size
    uint32_t version;       // SAR_UI_VERSION of the runtime
    uint32_t host;          // SAR_UI_HOST_*
    uint32_t pad;
    void *ctx;
    const char *port_version, *mod_dir, *mod_name;   // as SarPluginApi's
    // The menu language and the player at the time the table was handed out; a build gets the current ones.
    const char *language, *profile_name;

    void (*log)(void *ctx, const char *fmt, ...);   // the process's log (recomp_run.log in the game), prefixed with the mod
    // This mod's settings for the player playing (the next start's player, in the start screen): the same file as
    // SarPluginApi.setting_get / setting_set, so what a page stores in the start screen the plugin reads in the game.
    // Keys that start with "sar." are the runtime's own (a welcome step's "shown once").
    int (*setting_get)(void *ctx, const char *key, char *out, size_t cap);
    int (*setting_set)(void *ctx, const char *key, const char *value);
    // The runtime's text for key in the menu language, NULL when it has none: the runtime's until the language
    // changes, so pass it on at once.
    const char *(*i18n)(void *ctx, const char *key);

    // Each registers or, with an id already there, updates; 1 done, 0 refused (logged with the reason).
    int (*page)(void *ctx, const SarUiPage *page);
    int (*nav_item)(void *ctx, const SarUiNavItem *item);
    int (*tab)(void *ctx, const SarUiTab *tab);
    int (*home_item)(void *ctx, const SarUiHomeItem *item);
    int (*toast)(void *ctx, const SarUiToast *toast);
    // Takes away what this plugin registered with the id (kind SAR_UI_*; a page's sidebar entries go with it, one
    // entry is "page/entry"). Returns how many registrations went. A callback of one that went is not called again
    // once remove returned, except one already running.
    int (*remove)(void *ctx, uint32_t kind, const char *id);
    // A thread of the plugin's changed what a build would say: build again soon (the runtime builds a shown page
    // every frame it draws; this wakes one that waits for input).
    void (*invalidate)(void *ctx);
    // Shows a page over the current one (page_id NULL: back to the one before, or the drawer open closes). 1 asked.
    // page_id is a page of the plugin's, which comes as its SarUiPage.present says (a DRAWER page as the drawer over
    // what is on screen), or "core:" and a page id of the runtime's own for the player to go on there: "core:settings",
    // "core:settings/<tab>" ("core:settings/hacks"), "core:mods", and in the start screen also "core:profiles",
    // "core:setup", "core:update", "core:tools", "core:about", "core:whats_new", "core:get_mods". One the host does
    // not have is logged and ignored.
    int (*open)(void *ctx, const char *page_id);

    // Images for SarUiIcon, SarUiBuilder.image and a canvas's commands, as SarPluginApi.texture_create (RGBA8,
    // straight alpha, copied; 0 when refused). In the game these are that table's textures.
    uint32_t (*texture_create)(void *ctx, int width, int height, const uint8_t *rgba, int row_bytes, int flags);
    int (*texture_update)(void *ctx, uint32_t texture, const uint8_t *rgba, int row_bytes);
    void (*texture_destroy)(void *ctx, uint32_t texture);

    // cb(user) once, on the UI thread, after a fault in a callback removed the plugin's registrations (cb NULL:
    // nothing is told). One callback is kept: a second call replaces the first. It is forgotten once it ran, and
    // whenever the plugin's UI closes (what on_close tells of): set it again in each sar_ui_init. After a fault
    // nothing can be registered until the next start, but on_close still runs when the host ends.
    void (*on_fault)(void *ctx, void (*cb)(void *user), void *user);
    // cb(user) when this host is done with the plugin's UI: the start screen ends (Play or Quit; on Windows its
    // process then waits for the game's with the library still loaded, so stop your threads here), the player
    // disabled the mod on the Mods page, or the game ends. Registrations are gone when it returns. In the start screen
    // sar_ui_init is called again if the player enables the mod again.
    // One callback is kept (a second call replaces the first, cb NULL takes it away) and it runs at most once: the
    // runtime forgets it when it calls it, so a plugin whose sar_ui_init runs again sets it again there. It is not
    // called when the plugin's sar_ui_init declined or faulted before setting it, nor for a UI that never opened.
    void (*on_close)(void *ctx, void (*cb)(void *user), void *user);

    // ---- added within version 1 (SAR_UI_HAS(ui, SarUiApi, entry))
    // The folder for this mod's own files of the player playing (the next start's player, in the start screen) into
    // out: <player folder>/mod-data/<mod folder>, beside mod-settings. Outside the mod's folder, so it survives an
    // update or a new import of the mod (which replace that folder), and inside the player's, so each player profile
    // has its own. Made when asked for. UTF-8, '/' between its parts, no '/' at its end. 1 done; 0 when there is no
    // player folder, the folder cannot be made or cap is too small (out is then ""). Ask again rather than keep the
    // path in the start screen: the Profiles page may change the player.
    int (*data_dir)(void *ctx, char *out, size_t cap);
    // Opens an http:// or https:// address in the player's browser (through Steam's own in Big Picture and Gaming
    // Mode). 1: handed to the system. 0: it could not be (or is no such address), and for an address that is one the
    // runtime then shows it to the player to read or copy, so the plugin has nothing more to do.
    int (*open_url)(void *ctx, const char *url);
    // Puts text (at most 4095 bytes) on the system's clipboard; 1 done.
    int (*clipboard_set)(void *ctx, const char *utf8);
    // Asks the player a question (SarUiAsk); 1 waiting or shown, 0 refused.
    int (*ask)(void *ctx, const SarUiAsk *ask);
    // Sets or updates a step of the start screen's welcome (SarUiWelcome); 1 done, 0 refused.
    int (*welcome)(void *ctx, const SarUiWelcome *welcome);
    // A long text for SarUiBuilder.document, kept by the runtime under id until it is set again, removed (utf8 NULL,
    // or SarUiApi.remove with SAR_UI_DOCUMENT) or the plugin's UI closes: len bytes of UTF-8 (at most 256 KiB;
    // longer is cut at a character), copied. For what a builder string cannot hold (a privacy policy). Lines are
    // read as plain Markdown: "# " and "## " (and deeper) start a heading, "- " or "* " a list item, an empty line
    // ends a paragraph, the lines of a paragraph are joined; "**" is dropped and "[text](address)" shows as
    // "text (address)". Everything else is shown as written. 1 done, 0 refused.
    int (*document_set)(void *ctx, const char *id, const char *utf8, size_t len);
    // The mod's own text for key in the menu language of this moment, from its catalogs <mod folder>/i18n/<lang>.json
    // ("Languages" at the top: the format, the limits, the chain menu language -> base language -> en.json). Returns
    // fallback exactly as it was passed (NULL too) when no catalog of the chain has the key, when key is not a key
    // (NULL, empty, over 63 bytes, another character) and when the plugin's UI is closed.
    // A text of a catalog is the runtime's, read-only, and stays valid with the same bytes until this plugin's UI
    // closes (on_close has run; the host ended, or the player turned the mod off): also after the menu language
    // changed, when a new call gives the other language's text at another address. So a pointer may be kept through
    // a build or handed to another thread, but a text shown again later is asked for again, to follow the language.
    // Any thread; the first call in a language reads its files (some milliseconds), the later ones are a lookup.
    const char *(*text)(void *ctx, const char *key, const char *fallback);
    // text(ctx, key, fallback) into out (cap bytes with the NUL; cut at a whole character) with every {name} that is
    // one of the n names replaced by its value: "{n} saved" with names {"n"} and values {"3"} gives "3 saved". A
    // name is matched whole and as written; a brace that opens no name of the list stays in the text; a value NULL is
    // nothing; at most 16 names are looked at. Values are text: a number is the plugin's to print, in the form it
    // wants. Returns the bytes written without the NUL; 0 and "" when there is neither a text nor a fallback.
    size_t (*format)(void *ctx, const char *key, const char *fallback, const char *const *names,
                     const char *const *values, int n, char *out, size_t cap);

    // ---- added within version 1, later (SAR_UI_HAS(ui, SarUiApi, popup); SarUiPage.start_entry came with it)
    // Shows page_id, a page of the plugin's whatever its present says, as a popup (SAR_UI_PRESENT_POPUP's look) over
    // whatever is on screen. In the start screen: over the home or the page shown. In the game: while the overlay
    // is open, over it; while the game has the screen, the runtime brings its overlay up for the popup alone (the
    // game waits as with the menu, also while another plugin holds the menu with menu_redirect) and takes it down
    // when the popup closes, so the player is back in the game. A call made while the overlay is opening or closing
    // is kept, not dropped. page_id NULL: closes this plugin's popup (nothing when none is shown). Any thread.
    // It returns at once and the popup shows at a later frame: never wait for the player's answer in a hook of the
    // game's (the overlay is drawn and reads its input on the game's own present, which would never come); return,
    // and act on the answer in the entries' activate.
    // 1: shown or closed; 0: refused (no such page of the plugin's, its UI is closed or faulted, or in the game the
    // runtime's classic menu is in use, which shows no mod's page), logged.
    int (*popup)(void *ctx, const char *page_id);

    // ---- added within version 1, later (SAR_UI_HAS(ui, SarUiApi, open_entry))
    // A runtime that has open_entry also has, from the same release: SarUiToast's hold_button, hold_seconds,
    // dismiss_button and dismissed; SAR_UI_HOME_SHORTCUT items shown in the in-game overlay; SarUiBuilder.progress's
    // text "" for no text. Test this entry for any of them.
    // Opens page_id, a SAR_UI_LAYOUT_SIDEBAR_CONTENT page of the plugin's, exactly as open() does, with entry_id (a
    // shown nav_item of that page) chosen in its sidebar instead of start_entry. Any thread; the page shows at a
    // later frame.
    // 1: done; 0: refused (no such page of the plugin's, not a sidebar page, no such shown entry of it), logged.
    int (*open_entry)(void *ctx, const char *page_id, const char *entry_id);
} SarUiApi;

// The export, optional: SAR_PLUGIN_EXPORT int sar_ui_init(const SarUiApi *ui, uint32_t ui_version, const char **message).
// ui_version is the runtime's SAR_UI_VERSION (ui->version); ui stays valid until the process ends. Return 0 to go on;
// anything else declines (logged with message): the plugin's UI is left out, the plugin itself goes on.
typedef int (*SarUiInit)(const SarUiApi *ui, uint32_t ui_version, const char **message);

// In the game: the table from the plugin API's, NULL on a runtime without the extension (its table ends before
// extension) or without this version of it.
static inline const SarUiApi *sar_ui_get(const SarPluginApi *api) {
    if (!api || api->size < offsetof(SarPluginApi, extension) + sizeof api->extension || !api->extension) return NULL;
    return (const SarUiApi *)api->extension(SAR_UI_EXT_NAME, SAR_UI_VERSION);
}

#ifdef __cplusplus
}
#endif

#endif
