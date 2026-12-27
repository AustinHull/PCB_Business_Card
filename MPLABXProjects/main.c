#ifndef F_CPU
#define F_CPU 10000000UL
#endif

#include <avr/io.h>
#include <avr/interrupt.h>
#include <avr/sleep.h>
#include <util/delay.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "mcc_generated_files/system/system.h"
#include "mcc_generated_files/touch/touch.h"

extern volatile uint8_t measurement_done_touch;

#define MATRIX_W          4
#define MATRIX_H          4
#define NUM_LEDS          (MATRIX_W * MATRIX_H)
#define SWITCH_PIN_BM     PIN6_bm      /* PA6 MOSFET control switch */
#define LED_PIN_BM        PIN5_bm      /* PA5 NeoPixel data out */
#define TOUCH_PIN_BM      PIN4_bm      /* PA4 touch pad pin (physical pin 2 on 14-pin SOIC) */
#define TOUCH_SENSOR_ID   0U           /* Update to match the QTouch sensor index assigned to PA4 in MCC */
#define SERPENTINE_WIRING 0          /* 1 = zig-zag rows, 0 = progressive rows */
#define ACTIVE_MS         17000U     /* 17 seconds active animation */
#define TOUCH_POLL_MS 150U
#define FRAME_DELAY_MS    80U
#define SCROLL_STEP_MS    220U       /* Advance scroll column every ~220 ms */
#define SWITCH_DELAY_MS   5U

/* Adjust to match your Port A pin number (e.g., 5 for PA5) */
#define LED_IO_ADDR  _SFR_IO_ADDR(VPORTA.OUT)
#define LED_BIT_IDX  5

#define SEND_BIT_10MHZ(n) \
    "sbi %[io], %[bit]\n\t"          /* +1 cyc (1): Pin HIGH */ \
    "sbrc %[val], 7\n\t"             /* +1 cyc if bit7==0; +2 cyc if bit7==1 */ \
    "rjmp .L_one_%=_" #n "\n\t"      /* +2 cyc if bit7==1 -> jump to Bit-1 path */ \
    /* --- Bit 0 path: T0H = 2 cyc (200 ns), T0L = 6 cyc (600 ns) --- */ \
    "nop\n\t"                        /* +1 cyc (2): T0H = 200 ns */ \
    "cbi %[io], %[bit]\n\t"          /* Pin LOW (start of T0L) */ \
    "nop\n\t" "nop\n\t" "nop\n\t"    /* +3 cyc low */ \
    "nop\n\t" "nop\n\t"              /* +2 cyc low (600 ns total T0L) */ \
    "lsl %[val]\n\t"                 /* Shift next bit into bit 7 */ \
    "rjmp .L_done_%=_" #n "\n\t"     /* Jump over Bit-1 tail */ \
    /* --- Bit 1 path: T1H = 6 cyc (600 ns), T1L = 3 cyc (300 ns) --- */ \
    ".L_one_%=_" #n ":\n\t" \
    "nop\n\t" "nop\n\t" "nop\n\t"    /* +3 cyc */ \
    "nop\n\t"                        /* +1 cyc (600 ns total T1H from sbi) */ \
    "cbi %[io], %[bit]\n\t"          /* Pin LOW (start of T1L) */ \
    "lsl %[val]\n\t"                 /* +1 cyc low: shift next bit into bit 7 */ \
    "nop\n\t"                        /* +1 cyc low */ \
    "nop\n\t"                        /* +1 cyc low (300 ns total T1L before next sbi) */ \
    ".L_done_%=_" #n ":\n\t"

/* GRB byte buffer: 3 bytes per LED = 48 bytes total */
static uint8_t fb[NUM_LEDS * 3];
static volatile uint16_t rtc_ms_ticks = 0;

/* 4-row-tall (y=0..3) compact glyphs; bit 2 = col 0 (leftmost of glyph), bit 0 = col 2 */
typedef struct {
    uint8_t width;
    uint8_t rows[MATRIX_H];
} glyph4x4_t;

static const glyph4x4_t GLYPH_A = {
    3,
    {
        0b010, /*  #  */
        0b101, /* # # */
        0b111, /* ### */
        0b101  /* # # */
    }
};

static const glyph4x4_t GLYPH_U = {
    3,
    {
        0b101, /* # # */
        0b101, /* # # */
        0b101, /* # # */
        0b111  /* ### */
    }
};

static const glyph4x4_t GLYPH_S = {
    3,
    {
        0b111, /* ### */
        0b110, /* ##  */
        0b011, /*  ## */
        0b111  /* ### */
    }
};

static const glyph4x4_t GLYPH_T = {
    3,
    {
        0b111, /* ### */
        0b010, /*  #  */
        0b010, /*  #  */
        0b010  /*  #  */
    }
};

static const glyph4x4_t GLYPH_Y = {
    3,
    {
        0b101, /* # # */
        0b101, /* # # */
        0b010, /*  #  */
        0b010  /*  #  */
    }
};

static const glyph4x4_t GLYPH_N = {
    4,
    {
        0b1001, /* #  # */
        0b1101, /* ## # */
        0b1011, /* # ## */
        0b1001  /* #  # */
    }
};

static const glyph4x4_t GLYPH_H = {
    3,
    {
        0b101, /* # # */
        0b111, /* ### */
        0b101, /* # # */
        0b101  /* # # */
    }
};

static const glyph4x4_t GLYPH_L = {
    3,
    {
        0b100, /* #   */
        0b100, /* #   */
        0b100, /* #   */
        0b111  /* ### */
    }
};

static const glyph4x4_t GLYPH_SPACE = {
    2,
    {
        0b000,
        0b000,
        0b000,
        0b000
    }
};

/* Spells "A U S T Y N H U L L" with a trailing space for seamless wrap */
static const glyph4x4_t * const MESSAGE_GLYPHS[] = {
    &GLYPH_A, &GLYPH_SPACE,
    &GLYPH_U, &GLYPH_SPACE,
    &GLYPH_S, &GLYPH_SPACE,
    &GLYPH_T, &GLYPH_SPACE,
    &GLYPH_Y, &GLYPH_SPACE,
    &GLYPH_N, &GLYPH_SPACE,
    &GLYPH_H, &GLYPH_SPACE,
    &GLYPH_U, &GLYPH_SPACE,
    &GLYPH_L, &GLYPH_SPACE,
    &GLYPH_L, &GLYPH_SPACE, &GLYPH_SPACE
};

#define MESSAGE_GLYPH_COUNT (sizeof(MESSAGE_GLYPHS) / sizeof(MESSAGE_GLYPHS[0]))

/* Call this from MCC's RTC overflow callback if configured for ~1 ms ticks */
extern uint16_t measurement_period_store;

void app_rtc_ovf_callback(void) {
    touch_timer_handler(); /* Required so QTouch keeps scanning! */
#if (DEF_TOUCH_LOWPOWER_ENABLE == 1u)
    rtc_ms_ticks += measurement_period_store;
#else
    rtc_ms_ticks += DEF_TOUCH_MEASUREMENT_PERIOD_MS;
#endif
}

static uint16_t xy_to_index(uint8_t x, uint8_t y) {
    if (x >= MATRIX_W || y >= MATRIX_H) return 0;
#if SERPENTINE_WIRING
    if (y & 0x01) {
        return (uint16_t)y * MATRIX_W + ((MATRIX_W - 1) - x);
    }
#endif
    return (uint16_t)y * MATRIX_W + x;
}

static void set_pixel_rgb(uint8_t x, uint8_t y, uint8_t r, uint8_t g, uint8_t b) {
    uint16_t idx = xy_to_index(x, y) * 3U;
    fb[idx + 0] = g; /* WS2812B expects Green first */
    fb[idx + 1] = r; /* Red second */
    fb[idx + 2] = b; /* Blue third */
}

static void clear_all(void) {
    for (uint16_t i = 0; i < sizeof(fb); i++) {
        fb[i] = 0;
    }
}

static uint16_t message_total_cols(void) {
    uint16_t total = 0;
    for (uint8_t i = 0; i < MESSAGE_GLYPH_COUNT; i++) {
        total += (uint16_t)MESSAGE_GLYPHS[i]->width + 1U; /* +1 col spacing */
    }
    return (total > 0) ? total : 1U;
}

/* Samples virtual column `vcol` across all rows `y = 0..3` */
static uint8_t sample_message_column(uint16_t vcol, uint8_t y) {
    uint16_t cursor = 0;
    for (uint8_t i = 0; i < MESSAGE_GLYPH_COUNT; i++) {
        const glyph4x4_t *g = MESSAGE_GLYPHS[i];
        uint16_t slot_w = (uint16_t)g->width + 1U;
        if (vcol < cursor + slot_w) {
            uint8_t local_x = (uint8_t)(vcol - cursor);
            if (local_x >= g->width) {
                return 0; /* Inter-letter spacing column */
            }
            uint8_t shift = (uint8_t)((g->width - 1U) - local_x);
            return (uint8_t)((g->rows[y] >> shift) & 0x01U);
        }
        cursor += slot_w;
    }
    return 0;
}

/* Renders a 4-column window starting at `scroll_pos` moving right-to-left */
static void render_scrolling_text(uint16_t scroll_pos, uint16_t total_cols) {
    clear_all();
    for (uint8_t sx = 0; sx < MATRIX_W; sx++) {
        uint16_t vcol = (scroll_pos + sx) % total_cols;
        for (uint8_t y = 0; y < MATRIX_H; y++) {
            if (sample_message_column(vcol, y)) {
                /* Dim warm amber (max ~24) to keep current well within safe limits */
                set_pixel_rgb(sx, y, 24, 6, 0);
            }
        }
    }
}

static void send_byte_10mhz(uint8_t byte) {
    __asm__ __volatile__(
        SEND_BIT_10MHZ(7)
        SEND_BIT_10MHZ(6)
        SEND_BIT_10MHZ(5)
        SEND_BIT_10MHZ(4)
        SEND_BIT_10MHZ(3)
        SEND_BIT_10MHZ(2)
        SEND_BIT_10MHZ(1)
        SEND_BIT_10MHZ(0)
        : [val] "+r" (byte)
        : [io] "I" (LED_IO_ADDR), [bit] "I" (LED_BIT_IDX)
    );
}

/*
 * Sends `fb` at ~800 kHz (1.25 us = 25 cycles @ 20 MHz).
 * T1H ~ 0.75 us (15 cycles), T0H ~ 0.30 us (6 cycles).
 */
static void matrix_show(void) {
    const uint8_t *ptr = fb;
    uint16_t count = sizeof(fb);

    /* Ensure output pin starts LOW before shifting bits */
    VPORTA.OUT &= (uint8_t)~LED_PIN_BM;

    uint8_t sreg = SREG;
    cli();

    while (count--) {
        send_byte_10mhz(*ptr++);
    }

    /* Guarantee data line is LOW for reset/latch */
    VPORTA.OUT &= (uint8_t)~LED_PIN_BM;
    SREG = sreg;

    /* XL-5050RGBC-WS2812B requires >= 80 us low to latch frame */
    _delay_us(100);
}


/* Reads the key state from the last processed measurement. Deliberately does
 * not call touch_process(): doing so could start a new acquisition whose
 * result would sit unprocessed through the whole active window. */
static bool qtouch_sensor_touched(void) {
    return ((get_sensor_state(TOUCH_SENSOR_ID) & KEY_TOUCHED_MASK) != 0u);
}

#define RELEASE_MAX_MEASUREMENTS 50U  /* ~1 s at 20 ms per measurement */

/* Keeps measuring until the key reports released. The first result processed
 * here can be a stale acquisition from before the active window, and the
 * key needs more than one measurement to leave its touched/filter-out state,
 * so a single measurement is not enough to know the finger is gone. */
static void qtouch_wait_for_release(void) {
    for (uint8_t i = 0; i < RELEASE_MAX_MEASUREMENTS; i++) {
        measurement_done_touch = 0U;
        while (measurement_done_touch == 0U) {
            touch_process();
        }
        if (!qtouch_sensor_touched()) {
            break;
        }
    }
}

static void sleep_until_touch(void) {
    clear_all();
    matrix_show();

    /* Turn OFF P-channel MOSFET power to LEDs */
    VPORTA.OUT |= SWITCH_PIN_BM;

    /* Flush stale touch results and make sure the key is released, so the
     * next wake only counts as a touch if it is a new press */
    qtouch_wait_for_release();

    set_sleep_mode(SLEEP_MODE_STANDBY);
    sleep_enable();
    sei();
    sleep_cpu();
    sleep_disable();
}

static void qtouch_prepare_for_sleep(void) {
    /* Run at least 5 full touch cycles at startup so initial baseline calibration settles */
    for (uint8_t cycles = 0; cycles < 5U; cycles++) {
        measurement_done_touch = 0U;
        while (measurement_done_touch == 0U) {
            touch_process();
        }
    }
}

int main(void) {
    /* Initializes clock, pins, RTC, TCB0, and touch via MCC */
    SYSTEM_Initialize();
    RTC_SetOVFIsrCallback(app_rtc_ovf_callback);

    VPORTA.DIR |= (LED_PIN_BM | SWITCH_PIN_BM);
    VPORTA.OUT &= (uint8_t)~LED_PIN_BM;
    VPORTA.OUT |= SWITCH_PIN_BM;
    clear_all();
    matrix_show();

    sei();
    
    /* Calibrate touch sensor baseline before first sleep */
    qtouch_prepare_for_sleep();

    const uint16_t total_cols = message_total_cols();

    while (1) {
        sleep_until_touch();
        
        /* Complete the post-wakeup verification measurement */
        measurement_done_touch = 0U;
        while (measurement_done_touch == 0U) {
            touch_process();
        }

        if (!qtouch_sensor_touched()) {
            continue;
        }

        cli();
        rtc_ms_ticks = 0;
        VPORTA.OUT &= (uint8_t)~SWITCH_PIN_BM;
        _delay_ms(SWITCH_DELAY_MS);
        sei();

        uint16_t scroll_pos = 0;
        uint16_t last_scroll_ms = 0;
        uint16_t last_touch_ms = 0;

        while (1) {
            cli();
            uint16_t elapsed = rtc_ms_ticks;
            sei();

            if (elapsed >= ACTIVE_MS) {
                break;
            }

            if ((uint16_t)(elapsed - last_touch_ms) >= TOUCH_POLL_MS) {
                last_touch_ms = elapsed;
                //touch_process();
            }

            if ((uint16_t)(elapsed - last_scroll_ms) >= SCROLL_STEP_MS) {
                last_scroll_ms = elapsed;
                scroll_pos = (uint16_t)((scroll_pos + 1U) % total_cols);
            }

            render_scrolling_text(scroll_pos, total_cols);
            matrix_show();
            _delay_ms(FRAME_DELAY_MS);
        }
    }
}