/**
 * igr_dc.c — In-game reset (soft reset) for the Dreamcast build.
 *
 * Implements the Sega Dreamcast Software Creation Standards soft-reset rules;
 * see igr.h for the summary. Two outcomes:
 *
 *   Title loop -> IGR_ExitToBios(): stop audio and networking, then exit with
 *   the KOS exit path set to the Boot ROM menu. The old quit hotkey called
 *   exit() on the default ARCH_EXIT_RETURN path, which jumps back to whatever
 *   loaded the program; booted from disc there is nothing to return to, so
 *   the console crashed instead of reaching the BIOS. Under dcload (ip or
 *   serial) the path stays ARCH_EXIT_RETURN, the KOS default, so the program
 *   hands back to dcload as normal.
 *
 *   Main game  -> longjmp to main(), which tidies up the race/menu state and
 *   restarts the title sequence. All screen loops call platform_pump_events()
 *   at the top of their frame, so the jump always leaves from a frame
 *   boundary rather than from the middle of a load or a VMU write.
 */

#include <kos.h>
#include <arch/arch.h>
#include <arch/timer.h>
#include <dc/maple.h>
#include <dc/maple/controller.h>
#include <dc/maple/keyboard.h>
#include <dc/cdrom.h>
#include <dc/fs_dcload.h>
#include <stdlib.h>

#include "igr.h"

extern void StopCD(void);
extern void SFX_StopAll(void);
extern void StopAmbientSounds(void);
extern void CloseCDDevice(void);
extern void CloseDirectPlaySession(void);

jmp_buf g_igrJmpBuf;

static int s_jumpReady = 0;
static int s_inTitleLoop = 1;     /* boot starts in the title loop */

/* Disc-lid watch. Only a change from "lid shut" to "lid open" counts, so a
 * session started with the lid already open does not bounce straight to the
 * BIOS. */
#define LID_POLL_MS 500
static int s_lidSeenClosed = 0;
static volatile int s_lidOpen = 0;
static volatile int s_lidThreadRun = 0;

void IGR_SetJumpReady(void)
{
    s_jumpReady = 1;
}

void IGR_SetTitleLoop(int inTitleLoop)
{
    s_inTitleLoop = inTitleLoop ? 1 : 0;
}

#define IGR_PAD_COMBO (CONT_A | CONT_B | CONT_X | CONT_Y | CONT_START)

/* Any extra buttons held alongside the combo are ignored (4.1.2,
 * "Recommended"). Every connected controller is checked (4.1.3); arcade
 * sticks and racing controllers report through the same controller function
 * and use the same combo (18.3.2, 18.4.2). */
static int pad_combo_held(void)
{
    maple_device_t *dev;
    for (int i = 0; (dev = maple_enum_type(i, MAPLE_FUNC_CONTROLLER)) != NULL; i++) {
        cont_state_t *cs = (cont_state_t *)maple_dev_status(dev);
        if (cs && (cs->buttons & IGR_PAD_COMBO) == IGR_PAD_COMBO) {
            return 1;
        }
    }
    return 0;
}

/* Ctrl+Alt+Del on a Dreamcast keyboard (18.2.2). */
static int kbd_combo_held(void)
{
    maple_device_t *dev;
    for (int i = 0; (dev = maple_enum_type(i, MAPLE_FUNC_KEYBOARD)) != NULL; i++) {
        kbd_state_t *ks = (kbd_state_t *)maple_dev_status(dev);
        if (!ks) {
            continue;
        }
        uint8_t mods = ks->last_modifiers.raw;
        if ((mods & KBD_MOD_CTRL) && (mods & KBD_MOD_ALT) &&
            ks->key_states[KBD_KEY_DEL].is_down) {
            return 1;
        }
    }
    return 0;
}

int IGR_ComboHeld(void)
{
    return pad_combo_held() || kbd_combo_held();
}

/* After a reset the player is usually still holding the combo. Like Sonic
 * Adventure, the reset happens at once and the title screen then ignores the
 * controller until every combo button is let go: otherwise START would skip
 * past the title, A+B would start the attract demo, and the combo itself,
 * seen again on the title screen, would leave to the BIOS. */
static volatile int s_inputHeldOff = 0;

static int combo_buttons_down(void)
{
    maple_device_t *dev;
    for (int i = 0; (dev = maple_enum_type(i, MAPLE_FUNC_CONTROLLER)) != NULL; i++) {
        cont_state_t *cs = (cont_state_t *)maple_dev_status(dev);
        if (cs && (cs->buttons & IGR_PAD_COMBO)) {
            return 1;
        }
    }
    for (int i = 0; (dev = maple_enum_type(i, MAPLE_FUNC_KEYBOARD)) != NULL; i++) {
        kbd_state_t *ks = (kbd_state_t *)maple_dev_status(dev);
        if (ks && (ks->key_states[KBD_KEY_DEL].is_down ||
                   (ks->last_modifiers.raw & (KBD_MOD_CTRL | KBD_MOD_ALT)))) {
            return 1;
        }
    }
    return 0;
}

int IGR_InputHeldOff(void)
{
    if (s_inputHeldOff && !combo_buttons_down()) {
        s_inputHeldOff = 0;
    }
    return s_inputHeldOff;
}

void IGR_ExitToBios(void)
{
    /* Quiet the hardware before KOS shuts down: no music stream thread
     * reading the disc, no SFX voices, no network receive thread, no lid
     * watch starting another drive query. */
    s_lidThreadRun = 0;
    StopCD();
    SFX_StopAll();
    CloseDirectPlaySession();
    CloseCDDevice();

    arch_set_exit_path(dcload_type == DCLOAD_TYPE_NONE ? ARCH_EXIT_MENU
                                                       : ARCH_EXIT_RETURN);
    /* exit() runs the atexit hook that saves the option settings, then KOS
     * shuts down and takes the exit path chosen above. */
    exit(0);
}

static void reset_to_title(void)
{
    StopCD();
    StopAmbientSounds();    /* looping SFX hold their channels; SFX_StopAll skips those */
    SFX_StopAll();
    s_inputHeldOff = 1;     /* title ignores the pad until the combo is let go */
    longjmp(g_igrJmpBuf, 1);
}

/* Disc lid opened -> Boot ROM menu within 10 seconds (4.2.1). Retail-boot
 * behaviour only: under dcload the drive is not where the program came from,
 * so the lid is left alone, as with any other dcload program.
 *
 * The status query runs on its own thread, never the game's. KOS holds the
 * drive lock (_g1_ata_sem) for the whole of every disc command, seek
 * included, so cdrom_get_status() waits out any music-stream read in
 * progress: about a millisecond on an ODE, but over 100 ms on a burned
 * CD-R, which on the main thread would hitch the game. This thread can wait
 * as long as it needs; the main thread only reads the flag it sets. */
static void *lid_thread(void *param)
{
    (void)param;
    while (s_lidThreadRun) {
        int status = 0;
        if (cdrom_get_status(&status, NULL) == ERR_OK) {
            if (status == CD_STATUS_OPEN) {
                if (s_lidSeenClosed) {
                    s_lidOpen = 1;
                }
            }
            else {
                s_lidSeenClosed = 1;
            }
        }
        thd_sleep(LID_POLL_MS);
    }
    return NULL;
}

static int lid_opened(void)
{
    static int started = 0;

    if (dcload_type != DCLOAD_TYPE_NONE) {
        return 0;
    }
    if (!started) {
        started = 1;
        s_lidThreadRun = 1;
        if (thd_create(1, lid_thread, NULL) == NULL) {
            s_lidThreadRun = 0;         /* no thread: no lid watch */
        }
    }
    return s_lidOpen;
}

void IGR_Poll(void)
{
    if (lid_opened()) {
        IGR_ExitToBios();
    }

    /* Still holding the combo from the last reset: not a new one. */
    if (IGR_InputHeldOff()) {
        return;
    }

    if (!IGR_ComboHeld()) {
        return;
    }

    if (s_inTitleLoop || !s_jumpReady) {
        IGR_ExitToBios();
    }
    reset_to_title();
}
