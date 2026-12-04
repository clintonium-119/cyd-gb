#include <Arduino.h>
#include "hw_config.h"
#include "render_config.h"
#include "display.h"
#include "scale_bench.h"
#include "button_input.h"
#include "i2c_bus.h"
#include "input/combo.h"
#include "sd_manager.h"
#include "menu.h"
#include "emulator_bridge.h"
#include "bg_save.h"
#include "rom_store.h"
#include "settings.h"
#include "speaker.h"
#include "audio/mix.h"
#include "nfc_cart.h"
#include "cart_provision.h"
#include "cart_writer.h"
#include "picker_screen.h"
#include "diag.h"
#include "cart/boot.h"
#include "cart/catalog.h"
#include "cart/ndef.h"
#include "cart/ntag.h"
#include "ui/setup_copy.h"
#include "ui/theme_draw.h"
#include <SD.h>

// The stored volume index IS the mixer's index; the two lists are declared in
// different modules and nothing links them but this.
static_assert(SETTINGS_VOL_OFF == MIX_VOL_OFF && SETTINGS_VOL_LOW == MIX_VOL_LOW &&
                  SETTINGS_VOL_MED == MIX_VOL_MED && SETTINGS_VOL_HIGH == MIX_VOL_HIGH,
              "volume index encodings must agree");

static char cur_path[80] = {0};
static bool menu_req = false;
static settings_t settings;
static combo_state_t combo;

// Everything the decision table needs, gathered once at boot and never
// re-derived. main.cpp gathers inputs and executes actions; which action
// applies is decided in lib/gbcore/cart/boot.c and nowhere else.
static boot_input_t in;
static catalog_reader_t cat;
static bool cat_ok = false;

// The string the tag actually carried, kept for the Not found and Unreadable
// screens: what the person holding the cart can compare against is what was
// read, not a normalised form of it.
static char tag_payload[NDEF_TEXT_MAX + 1];

// Reads only. Every tag write in this firmware goes through cart_provision.
static const ntag_dev_t tag_dev = { NULL, nfc_transceive };

// Everything the Cart Info page shows, gathered once as the boot flow learns
// it and never re-derived: nothing here re-reads the cartridge or re-decides
// what it is. The UID lives in this struct for display and nowhere else — it
// is not persisted, and nothing outside the menu reads it.
static menu_cart_info_t cart_info;
// Whether the running game was started from the games list rather than a tag.
static bool list_launched = false;

// ─── Boot screens ───────────────────────────────────────────────────────────
// All boot drawing lands inside the game window. The printed bezel masks
// everything outside GAME_X/GAME_Y x GAME_W/GAME_H, so a screen centred on
// the 320x240 panel is partly hidden behind plastic on every unit.

// A 63-character file name at font 2 runs to roughly 500-750 px depending on
// which glyphs it uses, against a 240-px window, so a detail line wraps
// instead of running under the bezel. Four rows covers the longest name the
// store accepts even in all-wide glyphs, and still ends above the window's
// bottom edge — which is what the arguments to the shared helper say below.

// l1 is the condition, l2 the detail: the theme's notice, white on black
// with a grey detail, a fault and a next step alike. l1 drops from font 4 to
// the wrapped small font when the large one would not fit the window.
static void notice(const char* l1, const char* l2) {
    display_clear(UI_COL_BG);
    ui_notice(display_canvas(settings.game_x, settings.game_y), GAME_W, GAME_H,
              l1, l2, NULL, 0);
}

// Halt means halt: no retry loop, and no fallback browser unless the
// games-list mode is on. The DMG's mechanical interlock already forces a
// power-off to change carts, so the power cycle is the retry.
static void halt(const char* l1, const char* l2) {
    Serial.printf("[BOOT] halt: %s %s\n", l1, l2 ? l2 : "");
    notice(l1, l2);
    for (;;) {
        delay(1000);
    }
}

// A setup screen: its title and body come from the copy table, worded for
// the step the stored flags say this is and the cart on the reader. `code`
// is shown only on the write-failed screen.
static void setup_halt(enum setup_screen_e screen, int code) {
    char title[SETUP_COPY_MAX];
    char body[SETUP_COPY_MAX];

    setup_copy(screen, &in.flags, in.cls, code, title, sizeof(title), body,
               sizeof(body));
    halt(title, body);
}

// ─── Tag read ───────────────────────────────────────────────────────────────

// Fills only the tag-derived fields, deliberately: the setup flags and the
// pending record are loaded separately and the post-display retry calls this
// again, so clearing the whole struct here would discard them.
static void read_tag(boot_input_t* b) {
    b->tag = BOOT_TAG_NONE;
    b->cls = BOOT_CLASS_BLANK;
    b->rom[0] = '\0';
    b->auth = BOOT_AUTH_UNKNOWN;
    tag_payload[0] = '\0';

    uint8_t uid[7] = {0};
    uint8_t uid_len = 0;
    switch (nfc_detect(uid, &uid_len)) {
        case NFC_DETECT_NONE:
            return;
        case NFC_DETECT_MULTI:
            // Two targets means the shielding is still in the DMG, or a
            // second tag is in the field. Never pick one of them.
            b->tag = BOOT_TAG_MULTI;
            return;
        case NFC_DETECT_ERR:
            b->tag = BOOT_TAG_UNREADABLE;
            return;
        case NFC_DETECT_ONE:
            break;
    }

    uint8_t raw[NDEF_BUF_MAX];
    if (ntag_read_pages(&tag_dev, NTAG215_PAGE_USER_FIRST,
                        NDEF_BUF_MAX / NTAG_PAGE_SIZE, raw) != NTAG_OK) {
        b->tag = BOOT_TAG_UNREADABLE;
        return;
    }

    int rc = ndef_parse_text(raw, sizeof(raw), tag_payload, sizeof(tag_payload));
    if (rc == NDEF_BLANK) {
        b->cls = BOOT_CLASS_BLANK;
    } else if (rc == NDEF_OK) {
        if (boot_classify(tag_payload, &b->cls, b->rom, sizeof(b->rom))
            != BOOT_CLASSIFY_OK) {
            b->tag = BOOT_TAG_UNREADABLE;
            return;
        }
    } else {
        b->tag = BOOT_TAG_UNREADABLE;
        return;
    }

    // The configuration read doubles as the part check: a foreign
    // read-protected tag, or something that is not an NTAG215, refuses it,
    // and that shows the unreadable screen rather than a guess.
    uint8_t auth0 = 0;
    if (ntag_read_auth0(&tag_dev, &auth0) != NTAG_OK) {
        b->tag = BOOT_TAG_UNREADABLE;
        return;
    }
    b->auth = (auth0 == NTAG215_AUTH0_OPEN) ? BOOT_AUTH_OPEN : BOOT_AUTH_UNKNOWN;
    b->tag = BOOT_TAG_OK;
    Serial.printf("[BOOT] tag cls=%d rom='%s' auth0=0x%02X\n", (int)b->cls,
                  b->rom, auth0);
}

// Long enough to read, short enough not to feel like a delay in the boot.
#define PENDING_BANNER_MS 1500

static void show_pending_banner() {
    char title[CATALOG_TITLE_MAX];
    catalog_entry_t e;

    // The catalog's title when it has one, the file name otherwise: a
    // missing catalog means "no title", never a failure.
    const char* src = in.pending.rom;
    if (cat_ok && catalog_find(&cat, in.pending.rom, &e) == CATALOG_OK) {
        src = e.title;
    }
    strncpy(title, src, sizeof(title) - 1);
    title[sizeof(title) - 1] = '\0';

    char l1[CATALOG_TITLE_MAX + 16];
    snprintf(l1, sizeof(l1), "Pending: %s", title);

    const char* l2 = "insert your wildcard";
    if (in.pending.target == BOOT_TARGET_NEW_CART) {
        l2 = "insert a blank cart";
    } else if (in.pending.target == BOOT_TARGET_REWRITE) {
        l2 = "insert the cart to rewrite";
    }

    notice(l1, l2);
    delay(PENDING_BANNER_MS);
}

/*
 * One expander read per frame, fed to the combo state machine, which hands
 * back the word the emulator sees and at most one combo event. This replaces
 * the fork's 12 ms input task: at 60 fps the poll is more frequent than that
 * task was, it costs one I2C byte (~60 us) on the core that is already
 * running the emulation, and it removes a second writer of the joypad word.
 *
 * Every side effect of an event lives here rather than in the state machine,
 * which is what keeps that machine host-testable.
 */
static void poll_input(uint32_t now_ms) {
    uint8_t event = COMBO_EVENT_NONE;
    uint8_t volume = settings.volume;
    uint8_t brightness = settings.brightness;

    button_update();
    combo_update(&combo, button_get_buttons(), now_ms, &event);
    emu_set_joypad(combo_joypad(&combo));

    switch (event) {
        case COMBO_EVENT_MENU:
            menu_req = true;
            emu_state_thumb_arm();
            return;
        case COMBO_EVENT_FAST_FORWARD:
            // Runtime only: never stored, so every boot starts at 1x.
            emu_set_fast_forward(!emu_get_fast_forward());
            return;
        case COMBO_EVENT_VOL_UP:
            volume = combo_step_u8(volume, +1, SETTINGS_VOL_OFF, SETTINGS_VOL_HIGH, 1);
            break;
        case COMBO_EVENT_VOL_DOWN:
            volume = combo_step_u8(volume, -1, SETTINGS_VOL_OFF, SETTINGS_VOL_HIGH, 1);
            break;
        case COMBO_EVENT_BRIGHT_UP:
            brightness = combo_step_u8(brightness, +1, BL_MIN, 255, BL_STEP);
            break;
        case COMBO_EVENT_BRIGHT_DOWN:
            brightness = combo_step_u8(brightness, -1, BL_MIN, 255, BL_STEP);
            break;
        default:
            return;
    }

    // Nothing moved means the combo is being held against an end of its
    // range, so there is nothing to apply and nothing to write.
    if (volume == settings.volume && brightness == settings.brightness) {
        return;
    }

    if (volume != settings.volume) {
        settings.volume = volume;
        emu_set_volume(settings.volume);
    }
    if (brightness != settings.brightness) {
        settings.brightness = brightness;
        display_set_backlight(settings.brightness);
    }
    settings_save_coalesced(&settings, now_ms);
}

// ─── Automatic saves ───────────────────────────────────────────────────────
// Silent by design. There was a toast across the bottom of the game window
// here, held 400 ms so it could be read; the builder's verdict is that it is
// jarring and ugly, and on a cartridge console the save is meant to be
// invisible — the player never asked for it and cannot decline it. Removing
// the hold also gives back 400 ms of paused emulation per save, which the
// audio queue was riding out as silence.
//
// A failed save reports only over serial. The RAM is dirty again and the
// retry waits ten seconds, so nothing is lost to a single failure; a card
// that fails every time loses saves without telling the player, and if that
// is worth surfacing the RGB LED is the unobtrusive place for it.
//
// Two paths. During play, save_tick() copies cartridge RAM between frames
// and bg_save writes the copy from core 0, so the game never pauses; that is
// what gets an in-game save onto the card before a child switches off
// (BUG-0025). flush_save() covers the menu, a reset and the games list. When
// the copy could not be reserved, flush_save() is the only path, as before.

// A finished background write's outcome. A failure makes the RAM dirty again
// and holds the retry off for ten seconds.
static void save_collect(uint32_t now_ms) {
    if (bg_save_result() == BG_SAVE_FAILED) {
        emu_autosave_defer(now_ms);
    }
}

// Copy cartridge RAM and hand it to the writer. Clean from here on means
// "matches the copy"; the result says whether the copy reached the card.
static void save_kick() {
    uint32_t sz = 0;
    uint8_t* ram = emu_get_cart_ram(&sz);
    bg_save_take(ram);
    emu_clear_cart_ram_dirty();
    bg_save_start(cur_path);
}

// Once a frame, after the autosave tick. Writer busy is the rate limit.
static void save_tick(uint32_t now_ms) {
    if (!bg_save_ready() || !cur_path[0]) {
        return;
    }
    save_collect(now_ms);
    if (bg_save_idle() && emu_autosave_due(now_ms)) {
        save_kick();
    }
}

// Write cartridge RAM to the card before the menu, a reset or a restart.
// Self contained: it decides whether there is anything to do and pauses the
// pipeline itself, so every call site is one line.
//
// It always waits for a background write in flight, dirty or not: the copy
// clears dirty when it is taken, so a write can be on its way while the RAM
// reads clean, and a restart would cut it off and leave only a .tmp.
//
// Nothing else touches the card while a game runs, so waiting here is all
// the ordering the writer needs. Every other SD and stdio user reachable
// from play — the menu's state save and load, its snapshot, catalog,
// description and media reads, and the manual — runs on this task inside
// menu_open(), after this call; core 0's push task never touches the card.
static void flush_save(const char* why) {
    if (!cur_path[0]) {
        return;
    }
    if (bg_save_ready()) {
        if (bg_save_idle() && !emu_cart_ram_dirty()) {
            return;
        }
        // Paused, because this task stops producing frames while it waits,
        // and speaker_silence() holding the pin at mid-scale is quieter than
        // a starved chain repeating its last buffer.
        emu_pause_pipeline();
        bg_save_wait();
        save_collect(millis());
        if (emu_cart_ram_dirty()) {
            save_kick();
            bg_save_wait();
            bool ok = bg_save_result() != BG_SAVE_FAILED;
            if (!ok) {
                emu_autosave_defer(millis());
            }
            Serial.printf("[SAVE] %s: (%s)\n", why, ok ? "ok" : "fail");
        }
        emu_resume_pipeline();
        return;
    }

    if (!emu_cart_ram_dirty()) {
        return;
    }

    uint32_t sz = 0;
    uint8_t* ram = emu_get_cart_ram(&sz);
    if (sz == 0 || !ram) {
        return;
    }

    // The card write blocks this core for long enough that the DMA queue
    // would run dry, so the pipeline pauses, as above.
    emu_pause_pipeline();

    bool ok = sd_save_state(cur_path, ram, sz);
    if (ok) {
        emu_clear_cart_ram_dirty();
    } else {
        emu_autosave_defer(millis());
    }
    Serial.printf("[SAVE] %s: %u bytes (%s)\n", why, sz, ok ? "ok" : "fail");

    emu_resume_pipeline();
}

// The games list's way out: settings parked for a coalesced write land
// first, then the chip restarts into whatever the stored records now say.
static void restart_now() {
    settings_flush(millis(), true);
    Serial.flush();
    ESP.restart();
}

static void load_ram() {
    if(!cur_path[0]) return;
    uint32_t sz=0;
    uint8_t* cart_ram = emu_get_cart_ram(&sz);
    if (sz == 0) {
        Serial.println("[SAVE] Load skipped: cart RAM size is 0");
        return;
    }

    if (!cart_ram) {
        Serial.println("[SAVE] Load failed: cart RAM pointer is null");
        return;
    }

    if (sd_load_state(cur_path, cart_ram, sz)) {
        Serial.printf("[SAVE] Loaded %u bytes\n", sz);
    } else {
        Serial.printf("[SAVE] No load for %s\n", cur_path);
    }
}

// ─── Emulation loop ─────────────────────────────────────────────────────────
// Runs the menu request may wait for the save state's snapshot: a run can
// start mid-frame, so a whole frame needs two, and the rest cover a skipped
// frame or the LCD being off. Past this the menu opens without one.
#define MENU_SNAPSHOT_RUNS 4

// Never returns. A running game leads to the menu and back, and nowhere else:
// there is no path from one back to cart selection, and adding one would
// defeat the cartridge scheme.
void run_emu() {
    menu_req = false;
    combo_init(&combo);
    display_clear(TFT_BLACK);

    // loopTask is core 1 on arduino-esp32, which is what leaves core 0 to the
    // push task. Input is polled here too, so core 0 hosts nothing but the
    // push task. Logged once rather than assumed.
    Serial.printf("[EMU] emulation on core %d\n", xPortGetCoreID());

    uint8_t menu_runs = 0;

    for (;;) {
        uint32_t now = millis();
        poll_input(now);
        settings_flush(now, false);

        emu_run_frame();

        // The write flag the cartridge-RAM callback set becomes the dirty
        // state here, stamped with this frame's time: the callback is IRAM
        // resident and may not read a clock.
        emu_autosave_tick(now);
        save_tick(now);

        // The combo armed the snapshot; the game runs on, the combo masked
        // from it, until that frame is drawn.
        if (menu_req && (emu_state_thumb_ready()
                         || ++menu_runs >= MENU_SNAPSHOT_RUNS)) {
            Serial.printf("[MENU] snapshot %s after %u runs\n",
                          emu_state_thumb_ready() ? "ready" : "missing",
                          (unsigned)menu_runs);
            menu_req = false;
            menu_runs = 0;

            // Before the pause, because flush_save takes the bus itself.
            flush_save("menu");

            // Between frames, so nothing is half produced: stop the producer,
            // wait for the queue to drain and take the bus before anything
            // draws through `tft` directly.
            emu_pause_pipeline();

            // A coalesced save still parked here has to land before the menu
            // reads the struct, or it would be written back over whatever the
            // menu leaves in it.
            settings_flush(millis(), true);

            // The menu edits the struct in place and applies backlight and
            // palette as they change, so one write on the way out is all the
            // persistence this path needs — and is the only NVS write in it.
            enum menu_result_e r = menu_open(&settings, &cart_info);
            settings_save(&settings);
            // Separately, and keyed by the cartridge: the palette row is the
            // one thing in the menu that belongs to the game rather than to
            // the unit. Auto clears the override rather than storing one.
            settings_game_palette_save(cart_info.title, settings.palette);
            // The menu's Volume row edits the struct without applying it, so
            // the new index reaches the mixer here, on the way back to play.
            emu_set_volume(settings.volume);

            display_clear(TFT_BLACK);
            emu_resume_pipeline();

            // The menu polled the buttons on its own, so the state machine's
            // view of them is stale; start it clean rather than reporting the
            // release of whatever exited the menu as fresh input.
            combo_init(&combo);

            // After the resume, because flush_save pauses the pipeline itself,
            // and a no-op unless something dirtied cartridge RAM since the
            // menu-open flush. Before the restart, not after: gb_reset leaves
            // cartridge RAM alone, so the progress the player keeps is
            // whatever reached the card here.
            if (r == MENU_RESET) {
                flush_save("reset");
                emu_reset();
            }
            // Back to the list: the game's RAM is saved, and with the record
            // cleared and no tag the next boot opens the list.
            if (r == MENU_GAME_LIST) {
                flush_save("list");
                settings_list_game_clear();
                restart_now();
            }
        }

        taskYIELD();
    }
}

// ─── Load ───────────────────────────────────────────────────────────────────
// A load that fails halts, as it always has. A game remembered from the games
// list is forgotten first, so the next power-on opens the list again rather
// than repeating the same failure at every boot.
static void load_halt(const char* l1, const char* l2) {
    if (list_launched) {
        settings_list_game_clear();
    }
    halt(l1, l2);
}

// The loading screen's bar, where the writer's hold bar sits and drawn by the
// same helper. The track goes down with the first report, so an unchanged
// ROM, which copies nothing, keeps the plain notice. After that only the fill
// is repainted, once per whole percent.
static void load_progress(uint8_t pct, void* ctx) {
    int8_t* last = (int8_t*)ctx;

    if (pct == *last) {
        return;
    }
    ui_progress_bar(display_canvas(settings.game_x, settings.game_y),
                    UI_TEXT_X, GAME_H - UI_FOOT_H - UI_HELP_H + 2,
                    GAME_W - 2 * UI_TEXT_X, pct, *last >= 0);
    *last = (int8_t)pct;
}

// `name` is a ROM file name, not a path: exact match is the rule, and the
// legacy walk is the fallback for tags hand-written before the device could
// write them.
static void load_and_run(const char* name) {
    if (!sd_rom_path(name, cur_path, sizeof(cur_path))
        && !sd_rom_find_legacy(name, cur_path, sizeof(cur_path))) {
        load_halt("Not found:", tag_payload[0] ? tag_payload : name);
    }

    notice("Loading...", "");

    // Basename, not the path: it is what the store records and compares, and
    // deriving it here keeps it in step with cur_path instead of repeating the
    // file name as a second literal that could drift out of agreement.
    const char* rom_name = strrchr(cur_path, '/');
    rom_name = rom_name ? rom_name + 1 : cur_path;

    File rom_file = SD.open(cur_path, FILE_READ);
    if (!rom_file) {
        load_halt("Open failed", cur_path);
    }

    // Order is load-bearing, not incidental: a flash write stalls the other
    // core's instruction fetch, so the ROM must be in the partition before any
    // emulation task exists.
    int8_t last_pct = -1;
    bool in_flash = rom_store_init()
                    && rom_store_write(rom_file, rom_name, load_progress, &last_pct);
    rom_file.close();
    if (!in_flash) {
        load_halt("ROM store failed", "");
    }

    uint32_t rom_len = 0;
    const uint8_t* rom = rom_store_mmap(&rom_len);
    if (!rom) {
        load_halt("Map failed", "");
    }
    // Read on the stack: emu_init() copies it into gnuboy's own buffer.
    // With the logo switched off nothing is set, and the game starts at
    // 0x0100 as it does on a card without the boot ROM file.
    if (settings.boot_logo) {
        uint8_t boot_rom[DMG_BOOT_ROM_SIZE];
        if (sd_boot_rom_read(boot_rom, sizeof(boot_rom))) {
            emu_set_boot_rom(boot_rom);
        }
    }
    if (!emu_init(rom, rom_len)) {
        load_halt("Init failed", "");
    }

    // The menu's snapshot: the path the tag's name matched, and the header
    // title the mapped ROM has just made answerable. Gathered once, here,
    // because nothing after this point changes either.
    strncpy(cart_info.path, cur_path, sizeof(cart_info.path) - 1);
    cart_info.path[sizeof(cart_info.path) - 1] = '\0';
    emu_get_rom_title(cart_info.title, sizeof(cart_info.title));
    cart_info.from_list = list_launched;

    // The palette is the cartridge's, not the device's, so it is resolved
    // here rather than with the rest of the settings in setup(): the title it
    // is keyed by does not exist until the ROM is mapped. No override leaves
    // it at the default settings_defaults() put there, PALETTE_AUTO, and the
    // bridge has already built that cartridge's own colours in emu_init().
    if (settings_game_palette_load(cart_info.title, &settings.palette)) {
        emu_set_palette(settings.palette);
    }
    Serial.printf("[INIT] Palette: %s\n", emu_get_palette_name(settings.palette));

    // Protection for a tag that carries valid content but lost power between
    // its write and its protect. Here on purpose: the buttons are not polled
    // until run_emu() and the push task does not exist yet, so the I2C bus is
    // uncontended. A later change that starts polling earlier has to keep
    // this order. Never a halt — the game still plays and the next boot heals
    // again.
    if (boot_should_heal(&in)) {
        Serial.printf("[BOOT] heal -> %d\n", provision_heal());
    }

#if !defined(DEV_ROM_PATH) && !defined(DEV_WRITER)
    // The PN532 leaves its transmitter running after a detect, which would
    // be the whole session (bench, 2026-12-02: the battery drained faster
    // than expected). Every tag command of this boot is behind us here and
    // the bus is still uncontended, as for the heal above. Never a halt: a
    // reader that does not acknowledge costs battery, not the game.
    Serial.printf("[BOOT] RF field off -> %d\n", (int)nfc_field_off());
#endif

    // After the ROM is in flash, never before: the push task makes core 0 a
    // second consumer of the instruction cache, and a flash write stalls both
    // cores' fetch. Started once; a later game reuses the same task.
    emu_start_push_task();

    load_ram();
    // After the push task, for the same reason, and after the load so the
    // heap the copy is sized against is the heap play will run on. A
    // cartridge with no save, or a copy that cannot be had, leaves the menu,
    // reset and games-list saves as the only ones.
    uint32_t save_sz = 0;
    emu_get_cart_ram(&save_sz);
    if (save_sz) {
        bg_save_init(save_sz);
    }
    if (LED_G_PIN >= 0) digitalWrite(LED_G_PIN, LOW);
    run_emu();
}

// ─── Setup ──────────────────────────────────────────────────────────────────
void setup() {
    // Bench builds raise this. Serial.printf blocks once the TX buffer
    // fills, so a 150-character line costs 13 ms at 115200 - most of a
    // frame, on the frame path - and that is a tearing artefact of the
    // instrumentation rather than of the renderer (SERIAL_BAUD, 2026-09-21).
#ifndef SERIAL_BAUD
#define SERIAL_BAUD 115200
#endif
    Serial.begin(SERIAL_BAUD); delay(200);
    Serial.println("\n=== CYD-GB ===");

    // First, so the DAC is parked at mid-scale for the whole boot instead of
    // floating into an amplifier that is always live. Nothing about the DAC
    // or I2S0 touches the I2C bus, the panel or the card, so there is no
    // ordering cost. A refusal is logged and the unit plays silently — sound
    // is never a halt.
    if (!speaker_init()) {
        Serial.println("[SPK] no audio output");
    }
    if (LED_R_PIN >= 0) pinMode(LED_R_PIN, OUTPUT);
    if (LED_G_PIN >= 0) pinMode(LED_G_PIN, OUTPUT);
    if (LED_B_PIN >= 0) pinMode(LED_B_PIN, OUTPUT);
    if (LED_R_PIN >= 0) digitalWrite(LED_R_PIN, HIGH);
    if (LED_G_PIN >= 0) digitalWrite(LED_G_PIN, HIGH);
    if (LED_B_PIN >= 0) digitalWrite(LED_B_PIN, HIGH);

    // The tag read comes before the display and the SD card, and that order
    // is the point: the panel is dark and the card idle, which is the
    // quietest the RF environment gets, and the whole boot depends on this
    // one read.
    i2c_bus_init();
    button_init();

    // Diagnostic mode: Start+Select held at power-on, sampled here because the
    // expander is up and the tag has not been read. Two samples 10 ms apart,
    // the same stability the combo module asks for, so a bounce on the first
    // I2C read of a cold boot cannot enter it. Entering skips the tag read
    // entirely and never returns; the power switch is the exit.
    //
    // Deliberately outside the DEV_ROM_PATH guard: a bench build needs the
    // diagnostic screen as much as a shipped one does.
    const uint16_t diag_combo = GB_BTN_START | GB_BTN_SELECT;
    button_update();
    bool diag = (button_get_buttons() & diag_combo) == diag_combo;
    if (diag) {
        delay(10);
        button_update();
        diag = (button_get_buttons() & diag_combo) == diag_combo;
    }
#ifdef DEV_DIAG_NFC
    // Bench only: open diagnostics on the tag page with no buttons held.
    diag = true;
#endif
    if (diag) {
        Serial.println("[BOOT] diagnostics");
        // The reader comes up for the inspector's sake; no tag is read here.
        // Settings first: the unit's own reader gain is one of them.
        settings_defaults(&settings);
        settings_load(&settings);
        nfc_set_gain(settings.nfc_gain);
        bool nfc_ok = nfc_init();
        display_init();
        display_set_backlight(settings.brightness);
        display_set_trim(settings.trim_fpa, settings.trim_ratio);
        // A missing card is a page result in this mode, not a halt: a unit
        // whose card is the fault is exactly the unit a builder is holding.
        bool sd_ok = sd_init();
        diag_run(&settings, nfc_ok, sd_ok);
    }

#ifdef SCALE_BENCH
    // Bench only: the transposed scale cost against the row-major one. Sits
    // ahead of the tag read because it needs no cartridge, no card and no
    // display, and it never returns.
    scale_bench_run();
#endif

#if defined(DEV_ROM_PATH) && defined(DEV_WRITER)
#error "DEV_ROM_PATH and DEV_WRITER are separate bench builds"
#endif

    // Settings before the reader, not after: the unit's own receiver gain is
    // one of them, and the first tag read has to be made at it. This is an
    // NVS read and nothing else, so the panel is still dark and the card
    // still idle when the tag is read.
    settings_defaults(&settings);
    bool stored = settings_load(&settings);
    nfc_set_gain(settings.nfc_gain);

#if !defined(DEV_ROM_PATH) && !defined(DEV_WRITER)
    bool reader_ok = nfc_init();
    if (!reader_ok) {
        Serial.println("[BOOT] NFC reader did not answer");
    }
    read_tag(&in);
#endif

    settings_wizard_load(&in.flags);
    in.pending_set = settings_pending_load(&in.pending);
    in.list_mode = settings.list_mode;
    in.list_set = settings_list_game_load(in.list_rom, sizeof in.list_rom);

    display_init();
#ifdef PANEL_FILL_PROBE
    // Bench only: which way does the portrait window fill? See display.h.
    // Needs the display up and nothing else.
    display_fill_probe();
#endif
#ifdef PANEL_PROBE
    // Bench only: does this panel answer reads? See display.h. Runs before the
    // frame path exists, so it has the bus to itself.
    display_panel_probe();
#endif
    display_set_backlight(settings.brightness);
#ifdef PANEL_TRIM_FORCE
    // Bench only: one arm of a blind trim trial. Applies the porch the build
    // was given and ignores the stored one, so neither arm depends on what
    // NVS happens to hold and the two differ in exactly two numbers.
    // scripts/trim_ab.sh picks the arm and is the only thing that knows it.
    display_set_trim(PANEL_TRIM_FPA, PANEL_TRIM_RATIO);
#else
    display_set_trim(settings.trim_fpa, settings.trim_ratio);
#endif
#ifdef DEV_FRAMESKIP
    // Bench only: force the frameskip setting for a measurement build.
    settings.frameskip = DEV_FRAMESKIP;
#endif
    emu_set_frame_skip(settings.frameskip);
    emu_set_viewport(settings.game_x, settings.game_y);
    emu_set_volume(settings.volume);
    // No palette here: it is the cartridge's, and load_and_run() reports it
    // once the ROM that decides it has been mapped.
    Serial.printf("[INIT] Settings (%s): fs=%d bl=%d vol=%d gx=%d gy=%d "
                  "gain=%d\n",
                  stored ? "NVS" : "defaults",
                  settings.frameskip, settings.brightness,
                  settings.volume, settings.game_x, settings.game_y,
                  settings.nfc_gain);

#if !defined(DEV_ROM_PATH) && !defined(DEV_WRITER)
    // The retries, and only now that there is a screen to report the outcome
    // on. The reader gets exactly one; the tag gets up to NFC_BOOT_READS in
    // all, and a tag that reads on none of them is a halt.
    if (!reader_ok) {
        reader_ok = nfc_init();
    }
    // A reader that does not answer twice is the fault, not the tag: say so
    // rather than let the tag read fail and blame the cartridge. With the
    // games-list mode on it is treated as an empty slot instead, so the list
    // or the remembered game still boots; the first read may have left
    // UNREADABLE behind, so the outcome is set rather than read again.
    if (!reader_ok && !settings.list_mode) {
        halt("Reader not responding", "");
    }
    if (!reader_ok) {
        Serial.println("[BOOT] reader down, games list mode: no tag");
        in.tag = BOOT_TAG_NONE;
    } else if (in.tag != BOOT_TAG_OK) {
        read_tag(&in);
        // Past the second read only a miss is read again. Two targets is
        // an answer, not a miss, so it stands. hw_config.h has the count and
        // what it costs on an empty slot.
        int reads = 2;
        while (reads < NFC_BOOT_READS && in.tag != BOOT_TAG_OK
               && in.tag != BOOT_TAG_MULTI) {
            read_tag(&in);
            reads++;
        }
        Serial.printf("[BOOT] tag state %d after %d reads\n",
                      (int)in.tag, reads);
    }
#endif

    if (!sd_init()) {
        halt("SD Card Error!", "Insert FAT32 SD & reset");
    }
    cat_ok = sd_catalog_reader(&cat);

    if (in.pending_set) {
        show_pending_banner();
    }

    Serial.printf("[INIT] Heap: %u\n",ESP.getFreeHeap());
}

// ─── Loop ───────────────────────────────────────────────────────────────────
// Runs once. Every exit is a halt.
void loop() {
#ifdef DEV_ROM_PATH
    // Bench bypass: loads one fixed ROM by file name and issues no tag
    // command at all. The guards are in setup(), not here — skipping this
    // switch alone would still leave the reader polled and, worse, still hand
    // a real tag to boot_should_heal() in load_and_run(), so a bench build
    // would write protection to any unprotected cart put in front of it.
    // With the acquisition guarded, `in` keeps its static zero-initialised
    // value: in.tag is BOOT_TAG_NONE, which boot_should_heal() refuses, so
    // the heal cannot fire and needs no guard of its own. Anything that moves
    // `in` off file scope, or relaxes that predicate, has to guard the heal
    // explicitly.
    //
    // A build flag only — platformio.ini does not configure it and a
    // guard test asserts it never will, so no default build can acquire it.
    // Pass it per invocation, naming a file under /roms/gb:
    //
    //   PLATFORMIO_BUILD_FLAGS='-DDEV_ROM_PATH=\"mygame.gb\"' pio run -e cyd
    //
    load_and_run(DEV_ROM_PATH);
    return;
#endif

#ifdef DEV_WRITER
    // Bench only: the MENU cart's writer screen with no reader wired. The tag
    // read is guarded out in setup(), and the pick is logged and dropped: no
    // pending record, no tag command, so the build cannot make a cart.
    //
    //   PLATFORMIO_BUILD_FLAGS=-DDEV_WRITER pio run -e cyd
    //
    // Add -DDEV_WRITER_SETUP for the first-boot wizard's view of it instead:
    // the starters only, with the wildcard counted as done so Finish setup is
    // on the list too.
    {
        boot_selection_t dev_sel = {};
#ifdef DEV_WRITER_SETUP
        const enum writer_mode_e dev_mode = WRITER_MODE_IMMEDIATE;
        in.flags.wild_done = true;
#else
        const enum writer_mode_e dev_mode = WRITER_MODE_PENDING;
#endif
        enum boot_pick_e dev_pick = writer_open(dev_mode,
                                                cat_ok ? &cat : NULL,
                                                &in.flags, in.pending_set,
                                                NULL, &dev_sel);
        Serial.printf("[DEV] writer pick=%d rom=%s target=%u\n",
                      (int)dev_pick, dev_sel.rom, (unsigned)dev_sel.target);
        halt("Dev writer", "Nothing written. Power off");
    }
#endif

    enum boot_action_e action = boot_decide(&in);
    if (action == BOOT_NEED_AUTH) {
        // Asked for, never volunteered: the password goes to a tag only when
        // the outcome actually depends on the answer.
        in.auth = provision_auth_state();
        action = boot_decide(&in);
    }
    Serial.printf("[BOOT] action=%d\n", (int)action);

    boot_selection_t sel;
    enum boot_pick_e pick = BOOT_PICK_NONE;
    enum boot_pick_action_e pa = BOOT_PICK_INVALID;
    char detail[24];
    int rc = 0;

    switch (action) {
        case BOOT_HALT_NO_CART:
            if (!in.flags.setup_done) {
                setup_halt(SETUP_SCREEN_NO_CART, 0);
            }
            halt("No cartridge", "");
            break;
        case BOOT_HALT_SHIELDING:
            halt("Shielding fault", "");
            break;
        case BOOT_HALT_UNREADABLE:
            halt("Unreadable tag", tag_payload);
            break;
        case BOOT_HALT_BLANK:
            halt("Blank cart. Use your MENU cart", "");
            break;
        case BOOT_HALT_INSERT_WILDCARD:
            halt("Insert your wildcard", "");
            break;
        case BOOT_HALT_INSERT_BLANK:
            halt("Insert a blank cart", "");
            break;
        case BOOT_HALT_INSERT_GAME_CART:
            halt("Insert a game cart", "");
            break;
        case BOOT_HALT_SETUP_INSERT_BLANK:
            setup_halt(SETUP_SCREEN_WRONG_CART, 0);
            break;
        case BOOT_HALT_SETUP_FOREIGN:
            setup_halt(SETUP_SCREEN_FOREIGN, 0);
            break;

        // Re-entry already happened above; a second request means the tag
        // stopped answering between the two decisions.
        case BOOT_NEED_AUTH:
            halt("Unreadable tag", tag_payload);
            break;

        case BOOT_WIZARD_WRITE_MENU:
            rc = provision_wizard_menu(&in.flags);
            if (rc != 0) {
                setup_halt(SETUP_SCREEN_WRITE_FAILED, rc);
            }
            setup_halt(SETUP_SCREEN_MENU_DONE, 0);
            break;
        case BOOT_WIZARD_ADOPT_MENU:
            rc = provision_wizard_adopt(BOOT_CLASS_MENU, &in.flags);
            if (rc != 0) {
                setup_halt(SETUP_SCREEN_WRITE_FAILED, rc);
            }
            setup_halt(SETUP_SCREEN_MENU_DONE, 0);
            break;
        case BOOT_WIZARD_ADOPT_WILD:
            rc = provision_wizard_adopt(BOOT_CLASS_WILD, &in.flags);
            if (rc != 0) {
                setup_halt(SETUP_SCREEN_WRITE_FAILED, rc);
            }
            setup_halt(SETUP_SCREEN_WILD_DONE, 0);
            break;

        // One call site for the writer, every action that opens it.
        // boot_after_pick() takes the action that opened it precisely so the
        // caller does not need one entry point per mode: that is what keeps
        // "when can this device write a cart" a single auditable place.
        case BOOT_WIZARD_PICK_WILD:
        case BOOT_WIZARD_PICK_GAME:
        case BOOT_WIZARD_FINISH:
        case BOOT_WIZARD_CONFIRM_MENU:
        case BOOT_OPEN_WRITER: {
            enum writer_mode_e mode = WRITER_MODE_PENDING;
            char header[SETUP_COPY_MAX];
            char unused[SETUP_COPY_MAX];
            enum setup_screen_e list = SETUP_SCREEN_LIST_WILD;

            switch (action) {
                case BOOT_WIZARD_PICK_WILD:
                    mode = WRITER_MODE_IMMEDIATE;
                    break;
                case BOOT_WIZARD_PICK_GAME:
                    mode = WRITER_MODE_IMMEDIATE;
                    list = SETUP_SCREEN_LIST_GAME;
                    break;
                case BOOT_WIZARD_FINISH:
                    mode = WRITER_MODE_FINISH;
                    list = SETUP_SCREEN_LIST_FINISH;
                    break;
                case BOOT_WIZARD_CONFIRM_MENU:
                    mode = WRITER_MODE_MAKE_MENU;
                    list = SETUP_SCREEN_LIST_MAKE_MENU;
                    break;
                default:
                    break;
            }
            setup_copy(list, &in.flags, in.cls, 0, header, sizeof(header),
                       unused, sizeof(unused));
            pick = writer_open(mode, cat_ok ? &cat : NULL, &in.flags,
                               in.pending_set,
                               (mode == WRITER_MODE_PENDING) ? NULL : header,
                               &sel);
            pa = boot_after_pick(action, pick);
            switch (pa) {
                case BOOT_PICK_WRITE_WILD:
                case BOOT_PICK_WRITE_GAME:
                    rc = provision_wizard_write(pa, &sel, &in.flags);
                    if (rc != 0) {
                        setup_halt(SETUP_SCREEN_WRITE_FAILED, rc);
                    }
                    setup_halt(pa == BOOT_PICK_WRITE_WILD
                                   ? SETUP_SCREEN_WILD_DONE
                                   : SETUP_SCREEN_GAME_DONE,
                               0);
                    break;
                case BOOT_PICK_WRITE_MENU:
                    rc = provision_wizard_menu(&in.flags);
                    if (rc != 0) {
                        setup_halt(SETUP_SCREEN_WRITE_FAILED, rc);
                    }
                    setup_halt(SETUP_SCREEN_MENU_DONE, 0);
                    break;
                case BOOT_PICK_FINISH_SETUP:
                    rc = provision_wizard_finish(&in.flags);
                    if (rc != 0) {
                        setup_halt(SETUP_SCREEN_WRITE_FAILED, rc);
                    }
                    setup_halt(SETUP_SCREEN_FINISHED, 0);
                    break;
                case BOOT_PICK_RECORD_PENDING:
                    settings_pending_save(&sel);
                    halt("Power off, insert your wildcard, power on", "");
                    break;
                case BOOT_PICK_CLEAR_PENDING:
                    settings_pending_clear();
                    halt("Pending write cancelled. Power off", "");
                    break;
                case BOOT_PICK_HALT_MENU_CART:
                    halt("Menu cart", "");
                    break;
                // A setup list closes with nothing picked only when it had
                // nothing to show: no game list, or no starter in it.
                case BOOT_PICK_HALT_NO_SELECTION:
                    setup_halt(SETUP_SCREEN_NO_GAMES, 0);
                    break;
                case BOOT_PICK_RECORD_LIST_GAME:
                case BOOT_PICK_INVALID:
                    halt("Write failed", "");
                    break;
            }
            break;
        }

        // The games list: the picker screen in launch mode, which writes no
        // tag. A pick is recorded and the chip restarts, so the game boots
        // with a heap the list never touched.
        case BOOT_LIST_OPEN:
            pick = picker_screen_run(PICKER_MODE_LAUNCH,
                                     cat_ok ? &cat : NULL, &in.flags, false,
                                     NULL, &sel);
            pa = boot_after_pick(action, pick);
            if (pa == BOOT_PICK_RECORD_LIST_GAME) {
                Serial.printf("[BOOT] list pick %s\n", sel.rom);
                settings_list_game_save(sel.rom);
                restart_now();
            }
            halt("No cartridge", "");
            break;

        case BOOT_LIST_LOAD:
            list_launched = true;
            load_and_run(in.list_rom);
            break;

        case BOOT_EXECUTE_PENDING:
            notice("Writing cart...", "");
            rc = provision_execute_pending(&in.pending, in.cls);
            if (rc == NTAG_ERR_AUTH) {
                // Someone else's tag. The record stays for the right one.
                halt("Insert your wildcard", "");
            }
            if (rc != 0) {
                snprintf(detail, sizeof(detail), "code %d", rc);
                halt("Write failed", detail);
            }
            load_and_run(in.pending.rom);
            break;

        case BOOT_LOAD:
            load_and_run(in.rom);
            break;
    }

    // Unreachable: every arm above halts. Here so a future action added to
    // the table cannot silently fall through into a second loop() pass.
    halt("Unreadable tag", tag_payload);
}
