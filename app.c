#include "../../Pala_One_2_1/pala_app.h"
#include "../../Pala_One_2_1/pala_api.h"

__attribute__((section(".header")))
const PalaAppHeader pala_header = {
    .magic        = PALA_APP_MAGIC,
    .api_version  = PALA_API_VERSION,
    .name         = "Pomodoro",
    .entry_offset = 0,
    .reloc_offset = 0,
    .reloc_count  = 0,
};

#define LONG_PRESS_MS    850u
#define DAY_SECS         86400u

#define PHASE_IDLE         0u
#define PHASE_FOCUS        1u
#define PHASE_SHORT_BREAK  2u
#define PHASE_LONG_BREAK   3u
#define PHASE_DONE         4u

#define FOCUS_SECS         (25u * 60u)
#define SHORT_BREAK_SECS   (5u  * 60u)
#define LONG_BREAK_SECS    (15u * 60u)
#define ROUNDS_PER_CYCLE   4u

#define INVALID_MIN        0xFFFFFFFFu

typedef struct {
    uint32_t version;        /* schema version, currently 1 */
    uint32_t phase;          /* PHASE_* */
    uint32_t phaseStartSec;  /* rtcSeconds() at phase start */
    uint32_t prevPhase;      /* the phase that just completed; only meaningful in PHASE_DONE */
    uint32_t cycle;          /* focus rounds completed in current cycle (0..ROUNDS_PER_CYCLE) */
    uint32_t firstRtcSec;    /* baseline for day-index math */
    uint32_t todayDay;       /* day index that `todayPomos` belongs to */
    uint32_t todayPomos;
    uint32_t totalPomos;
} SavedState;

static uint32_t phaseDur(uint32_t phase) {
    if (phase == PHASE_FOCUS)       return FOCUS_SECS;
    if (phase == PHASE_SHORT_BREAK) return SHORT_BREAK_SECS;
    if (phase == PHASE_LONG_BREAK)  return LONG_BREAK_SECS;
    return 0;
}

static int isRunningPhase(uint32_t phase) {
    return phase == PHASE_FOCUS
        || phase == PHASE_SHORT_BREAK
        || phase == PHASE_LONG_BREAK;
}

static uint32_t dayOf(uint32_t now, uint32_t base) {
    if (now < base) return 0;
    return (now - base) / DAY_SECS;
}

static void rollDaily(SavedState* s, uint32_t now) {
    uint32_t d = dayOf(now, s->firstRtcSec);
    if (s->todayDay != d) {
        s->todayDay    = d;
        s->todayPomos  = 0;
    }
}

/* Round number currently being worked on (1..ROUNDS_PER_CYCLE).
   FOCUS shows the round it's part of; breaks show the round whose focus they follow;
   DONE shows the round of the just-completed phase. */
static uint32_t currentRoundNum(const SavedState* s) {
    if (s->phase == PHASE_FOCUS || s->phase == PHASE_IDLE) {
        return s->cycle + 1;
    }
    return (s->cycle == 0) ? 1 : s->cycle;
}

static void drawIdle(const PalaAPI* api, const SavedState* s) {
    char buf[40];
    api->clearScreen();
    api->drawHeader("Pomodoro");
    api->drawTextAt(70, 36, "Ready to focus?", 1);
    api->drawTextAt(50, 56, "25 min focus session", 0);
    api->snprintf_wrap(buf, sizeof(buf), "Round %u of %u",
                       (unsigned)currentRoundNum(s), (unsigned)ROUNDS_PER_CYCLE);
    api->drawTextAt(85, 76, buf, 0);
    api->snprintf_wrap(buf, sizeof(buf), "Today: %u   All-time: %u",
                       (unsigned)s->todayPomos, (unsigned)s->totalPomos);
    api->drawTextAt(40, 96, buf, 0);
    api->drawTextAt(40, 118, "Click = start    Hold = exit", 1);
    api->refreshDisplay();
}

static void drawRunning(const PalaAPI* api, const SavedState* s, uint32_t remainingSec) {
    char buf[24];
    api->clearScreen();
    api->drawHeader("Pomodoro");

    /* Phase label, manually centered (no character-width API). */
    if (s->phase == PHASE_FOCUS)             api->drawTextAt(107, 34, "FOCUS",       1);
    else if (s->phase == PHASE_SHORT_BREAK)  api->drawTextAt(92,  34, "SHORT BREAK", 1);
    else                                     api->drawTextAt(95,  34, "LONG BREAK",  1);

    /* Big remaining-minutes number. We refresh only on minute change, so the
       displayed value can be a few seconds stale before the next minute boundary. */
    uint32_t mins = remainingSec / 60u + ((remainingSec % 60u) ? 1u : 0u);
    if (mins == 0) mins = 1; /* a 0 here means we're mid-transition to DONE */
    api->snprintf_wrap(buf, sizeof(buf), "%u min", (unsigned)mins);
    api->drawCenteredLarge(buf);

    api->snprintf_wrap(buf, sizeof(buf), "Round %u of %u",
                       (unsigned)currentRoundNum(s), (unsigned)ROUNDS_PER_CYCLE);
    api->drawTextAt(85, 104, buf, 0);

    api->drawTextAt(55, 118, "2x = skip   Hold = exit", 0);
    api->refreshDisplay();
}

static void drawDone(const PalaAPI* api, const SavedState* s) {
    char buf[40];
    api->clearScreen();
    api->drawHeader("Pomodoro");

    if (s->prevPhase == PHASE_FOCUS) {
        api->drawTextAt(100, 34, "Focus done!", 1);
        if (s->cycle >= ROUNDS_PER_CYCLE) {
            api->drawTextAt(60, 56, "Long break next (15 min)", 0);
        } else {
            api->drawTextAt(60, 56, "Short break next (5 min)", 0);
        }
    } else if (s->prevPhase == PHASE_LONG_BREAK) {
        api->drawTextAt(85, 34, "Long break done!", 1);
        api->drawTextAt(72, 56, "Focus next (25 min)", 0);
    } else {
        api->drawTextAt(80, 34, "Short break done!", 1);
        api->drawTextAt(72, 56, "Focus next (25 min)", 0);
    }

    api->snprintf_wrap(buf, sizeof(buf), "Today: %u   All-time: %u",
                       (unsigned)s->todayPomos, (unsigned)s->totalPomos);
    api->drawTextAt(40, 88, buf, 0);

    api->drawTextAt(48, 118, "Click = continue   Hold = exit", 1);
    api->refreshDisplay();
}

void app_main(const PalaAPI* api) {
    SavedState s;
    int hasSave = (api->storageRead("pomodoro", &s, sizeof(s)) == (int)sizeof(s));
    uint32_t now = api->rtcSeconds();

    if (!hasSave || s.version != 1) {
        s.version       = 1;
        s.phase         = PHASE_IDLE;
        s.phaseStartSec = 0;
        s.prevPhase     = PHASE_IDLE;
        s.cycle         = 0;
        s.firstRtcSec   = now;
        s.todayDay      = 0;
        s.todayPomos    = 0;
        s.totalPomos    = 0;
    }

    /* RTC went backwards (battery died): reset day baseline and abandon any
       active session whose timestamp is now nonsense. Keep cumulative total. */
    if (now < s.firstRtcSec) {
        s.firstRtcSec = now;
        s.todayDay    = 0;
        s.todayPomos  = 0;
        if (isRunningPhase(s.phase) || s.phase == PHASE_DONE) {
            s.phase     = PHASE_IDLE;
            s.prevPhase = PHASE_IDLE;
            s.cycle     = 0;
        }
    }

    rollDaily(&s, now);

    /* Did a phase complete while the app was closed or the device asleep? */
    if (isRunningPhase(s.phase) && now >= s.phaseStartSec) {
        uint32_t elapsed = now - s.phaseStartSec;
        uint32_t dur     = phaseDur(s.phase);
        if (elapsed >= dur) {
            uint32_t prev = s.phase;
            s.phase     = PHASE_DONE;
            s.prevPhase = prev;
            if (prev == PHASE_FOCUS) {
                s.cycle      += 1;
                s.todayPomos += 1;
                s.totalPomos += 1;
            }
        }
    }

    api->storageWrite("pomodoro", &s, sizeof(s));

    int needsRedraw       = 1;
    uint32_t lastDispMin  = INVALID_MIN;
    uint32_t pressStart   = 0;

    while (1) {
        uint32_t mNow   = api->millisNow();
        uint32_t rtcNow = api->rtcSeconds();

        /* Long-press exit, same pattern as the other examples. */
        if (api->buttonPressed()) {
            if (pressStart == 0) pressStart = mNow;
            if ((mNow - pressStart) >= LONG_PRESS_MS) {
                api->storageWrite("pomodoro", &s, sizeof(s));
                return;
            }
        } else {
            pressStart = 0;
        }

        /* Phase completion tick. */
        if (isRunningPhase(s.phase) && rtcNow >= s.phaseStartSec) {
            uint32_t elapsed = rtcNow - s.phaseStartSec;
            uint32_t dur     = phaseDur(s.phase);
            if (elapsed >= dur) {
                uint32_t prev = s.phase;
                s.phase     = PHASE_DONE;
                s.prevPhase = prev;
                if (prev == PHASE_FOCUS) {
                    rollDaily(&s, rtcNow);
                    s.cycle      += 1;
                    s.todayPomos += 1;
                    s.totalPomos += 1;
                }
                api->storageWrite("pomodoro", &s, sizeof(s));
                lastDispMin = INVALID_MIN;
                needsRedraw = 1;
            }
        }

        /* Button gesture handling. */
        uint8_t evt = api->pollEvent();
        if (s.phase == PHASE_IDLE && evt == PALA_CLICK) {
            s.phase         = PHASE_FOCUS;
            s.phaseStartSec = rtcNow;
            api->storageWrite("pomodoro", &s, sizeof(s));
            lastDispMin = INVALID_MIN;
            needsRedraw = 1;
        } else if (s.phase == PHASE_DONE && evt == PALA_CLICK) {
            uint32_t prev = s.prevPhase;
            if (prev == PHASE_FOCUS) {
                if (s.cycle >= ROUNDS_PER_CYCLE) {
                    s.phase = PHASE_LONG_BREAK;
                } else {
                    s.phase = PHASE_SHORT_BREAK;
                }
            } else if (prev == PHASE_LONG_BREAK) {
                s.cycle = 0;
                s.phase = PHASE_FOCUS;
            } else {  
                s.phase = PHASE_FOCUS;
            }
            s.phaseStartSec = rtcNow;
            api->storageWrite("pomodoro", &s, sizeof(s));
            lastDispMin = INVALID_MIN;
            needsRedraw = 1;
        } else if (isRunningPhase(s.phase) && evt == PALA_DOUBLE) {
            uint32_t prev = s.phase;
            s.phase     = PHASE_DONE;
            s.prevPhase = prev;
            api->storageWrite("pomodoro", &s, sizeof(s));
            lastDispMin = INVALID_MIN;
            needsRedraw = 1;
        }
        if (isRunningPhase(s.phase) && rtcNow >= s.phaseStartSec) {
            uint32_t elapsed   = rtcNow - s.phaseStartSec;
            uint32_t dur       = phaseDur(s.phase);
            uint32_t remaining = (elapsed >= dur) ? 0 : (dur - elapsed);
            uint32_t curMin    = remaining / 60u + ((remaining % 60u) ? 1u : 0u);
            if (curMin == 0) curMin = 1;
            if (curMin != lastDispMin) {
                lastDispMin = curMin;
                needsRedraw = 1;
            }
        }

        if (needsRedraw) {
            uint32_t rtcAtDraw = api->rtcSeconds();
            if (s.phase == PHASE_IDLE) {
                drawIdle(api, &s);
            } else if (s.phase == PHASE_DONE) {
                drawDone(api, &s);
            } else {
                uint32_t elapsed   = (rtcAtDraw >= s.phaseStartSec)
                                   ? (rtcAtDraw - s.phaseStartSec) : 0;
                uint32_t dur       = phaseDur(s.phase);
                uint32_t remaining = (elapsed >= dur) ? 0 : (dur - elapsed);
                drawRunning(api, &s, remaining);
            }
            needsRedraw = 0;
        }

        api->delayMs(100);
    }
}
