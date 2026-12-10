/*
 * Advanced PWM Driver
 *
 * Copyright 2021-2024 José Antonio Jiménez Campos (@RavenSystem)
 *
 */

#include <string.h>

#ifdef ESP_PLATFORM

#include "driver/gpio.h"
#include "driver/gptimer.h"
#include "esp_attr.h"

#define gpio_write(gpio, value)             gpio_set_level(gpio, value)

#define ADV_PWM_TIMER_RESOLUTION            (8 * 1000 * 1000)  // 8MHz

#else

#include <espressif/esp_common.h>
#include <espressif/sdk_private.h>
#include <esp8266.h>
#include <FreeRTOS.h>

#ifdef ADV_PWM_NMI
#include <timers.h>
#include <esp/dport_regs.h>
#include <esp/gpio_regs.h>

// Sets the MAC timer 0 callback, called by the Wi-Fi NMI (libpp, IRAM).
// The Wi-Fi blobs themselves only use MAC timer 1.
extern void sdk_wDev_MacTimSetFunc(void (*func)(void));
#endif

#endif

#include "adv_pwm.h"

#define ADV_PWM_FREQUENCY_DEFAULT           (305)

typedef struct _adv_pwm_channel {
    uint16_t duty[8];
    
    uint16_t dithering;
    uint8_t gpio: 6;    // 5 bits
    bool inverted: 1;
    bool leading: 1;
    uint8_t _align;
    
#ifdef ADV_PWM_NMI
    uint32_t seg_us[8];         // First segment length, us
    uint32_t seg_cc80[8];       // First segment length, CPU cycles at 80 MHz
    uint32_t edge_abs;          // Pending edge, MAC time (us)
    uint32_t second_us;         // Second segment length this period
    uint8_t pending;
    uint8_t short_second;
    uint8_t in_second;
    int32_t adj_us;             // >0 shortens next first segment, <0 lengthens it
#endif

    struct _adv_pwm_channel* next;
} adv_pwm_channel_t;

typedef struct _adv_pwm_config {
    uint16_t current_duty;
    uint8_t cycle: 3;
    bool is_running: 1;
    uint8_t zc_status: 4;   // 2 bits
    uint8_t _align;
    
    uint32_t max_load;
    
#ifdef ESP_PLATFORM
    gptimer_handle_t gptimer;
#endif
    
#ifdef ADV_PWM_NMI
    uint32_t period_us;
#endif

    adv_pwm_channel_t* adv_pwm_channels;
} adv_pwm_config_t;

static adv_pwm_config_t* adv_pwm_config = NULL;

static adv_pwm_channel_t* adv_pwm_channel_find_by_gpio(const uint8_t gpio) {
    if (adv_pwm_config) {
        adv_pwm_channel_t* adv_pwm_channel = adv_pwm_config->adv_pwm_channels;
        while (adv_pwm_channel && adv_pwm_channel->gpio != gpio) {
            adv_pwm_channel = adv_pwm_channel->next;
        }

        return adv_pwm_channel;
    }
    
    return NULL;
}

int adv_pwm_get_dithering(const uint8_t gpio) {
    adv_pwm_channel_t* adv_pwm_channel = adv_pwm_channel_find_by_gpio(gpio);
    if (adv_pwm_channel) {
        return adv_pwm_channel->dithering;
    }
    
    return -1;
}

int adv_pwm_get_duty(const uint8_t gpio) {
    adv_pwm_channel_t* adv_pwm_channel = adv_pwm_channel_find_by_gpio(gpio);
    if (adv_pwm_channel) {
        return ((UINT16_MAX - adv_pwm_channel->duty[0]) + (UINT16_MAX - adv_pwm_channel->duty[1]) + (UINT16_MAX - adv_pwm_channel->duty[2]) + (UINT16_MAX - adv_pwm_channel->duty[3])) >> 2;
    }
    
    return -1;
}

#ifdef ESP_PLATFORM
static void IRAM_ATTR zero_crossing_interrupt(void* args) {
    gptimer_stop(adv_pwm_config->gptimer);
#else
static void IRAM zero_crossing_interrupt(const uint8_t gpio) {
#endif
    adv_pwm_config->current_duty = 0;
    adv_pwm_config->zc_status = 1;
    
    // Restart timer
#ifdef ESP_PLATFORM
    gptimer_alarm_config_t alarm_config = {
        .alarm_count = 1,
    };
    gptimer_set_alarm_action(adv_pwm_config->gptimer, &alarm_config);
    gptimer_set_raw_count(adv_pwm_config->gptimer, 0);
    gptimer_start(adv_pwm_config->gptimer);
#else
    timer_set_load(FRC1, 1);
#endif
}

#ifdef ESP_PLATFORM
static bool IRAM_ATTR adv_pwm_worker(gptimer_handle_t gptimer, const gptimer_alarm_event_data_t *edata, void *args) {
    gptimer_stop(gptimer);
#else
static void IRAM adv_pwm_worker() {
#endif
    unsigned int next_load = adv_pwm_config->max_load;
    unsigned int next_duty = UINT16_MAX;
    
    adv_pwm_channel_t* adv_pwm_channel = adv_pwm_config->adv_pwm_channels;
    if (adv_pwm_config->current_duty == 0) {
        adv_pwm_config->cycle++;
        
        while (adv_pwm_channel) {
            if (adv_pwm_channel->duty[adv_pwm_config->cycle] == 0 ||
                (!adv_pwm_channel->leading && adv_pwm_config->zc_status == 2 && adv_pwm_channel->duty[adv_pwm_config->cycle] < UINT16_MAX)) {
                gpio_write(adv_pwm_channel->gpio, adv_pwm_channel->inverted);
            } else {
                gpio_write(adv_pwm_channel->gpio, 1 ^ adv_pwm_channel->inverted);
            }
            
            adv_pwm_channel = adv_pwm_channel->next;
        }
        
        adv_pwm_channel = adv_pwm_config->adv_pwm_channels;
    }
    
    if (adv_pwm_config->zc_status == 2) {
#ifdef ESP_PLATFORM
        return 0;
#else
        return;
#endif
    }
    
    while (adv_pwm_channel) {
        if (adv_pwm_channel->duty[adv_pwm_config->cycle] <= adv_pwm_config->current_duty) {
            gpio_write(adv_pwm_channel->gpio, adv_pwm_channel->inverted);
        } else if (adv_pwm_channel->duty[adv_pwm_config->cycle] > adv_pwm_config->current_duty &&
                   adv_pwm_channel->duty[adv_pwm_config->cycle] < next_duty) {
            next_duty = adv_pwm_channel->duty[adv_pwm_config->cycle];
        }
        
        adv_pwm_channel = adv_pwm_channel->next;
    }
    
    next_load = (next_duty - adv_pwm_config->current_duty) * adv_pwm_config->max_load / UINT16_MAX;
    
    if (next_duty == UINT16_MAX) {
        adv_pwm_config->current_duty = 0;
        if (adv_pwm_config->zc_status == 1) {
            adv_pwm_config->zc_status = 2;
            //next_load = next_load >> 1;
        }
    } else {
        adv_pwm_config->current_duty = next_duty;
    }
    
    if (next_load == 0) {
        next_load = 1;
    }
    
#ifdef ESP_PLATFORM
    gptimer_alarm_config_t alarm_config = {
        .alarm_count = next_load,
    };
    gptimer_set_alarm_action(gptimer, &alarm_config);
    gptimer_set_raw_count(gptimer, 0);
    gptimer_start(gptimer);
    
    return 0;
#else
    timer_set_load(FRC1, next_load);
#endif
}

#ifdef ADV_PWM_NMI
/*
 * ESP8266: PWM edges from the Wi-Fi MAC timer 0 NMI.
 *
 * In this SDK the Wi-Fi MAC interrupt is the NMI, so the FRC1 software PWM
 * (a maskable interrupt) is delayed by every Wi-Fi NMI, critical section and
 * flash operation, and each late "off" edge shows as a brief bright flash.
 * Edges generated from the NMI cannot be delayed by any of those. MAC timer 0
 * is not used by the Wi-Fi blobs (they use MAC timer 1).
 *
 * - NMI context: IRAM code and DRAM data only, no FreeRTOS, libc or libgcc
 *   helpers. All duty math is precomputed in task context.
 * - Edges are written when the NMI arrives. Only segments up to NMI_BUSY_US
 *   are generated by busy-waiting on CCOUNT inside the NMI, so short pulses
 *   keep their width and the NMI stays short.
 * - The MAC counter (TSF) is only the wake-up alarm. It can jump, so the
 *   engine resyncs instead of replaying periods.
 * - FRC1 engine is used until the MAC timer NMI is seen working, whenever it
 *   stops, and for setups this engine does not handle (zero-crossing, GPIO16,
 *   frequency out of range).
 */

#define NMI_BUSY_US                 (12)
#define NMI_MAX_CHANNELS            (8)
#define NMI_FREQ_MIN                (16)
#define NMI_FREQ_MAX                (2000)
#define NMI_WATCHDOG_MS             (50)

enum { ENGINE_NONE = 0, ENGINE_FRC1, ENGINE_NMI };

static volatile uint8_t nmi_active = false;
static volatile uint32_t nmi_heartbeat = 0;
static uint32_t nmi_next_grid = 0;
static uint8_t nmi_cycle = 0;

static uint8_t engine = ENGINE_NONE;
static TimerHandle_t nmi_wd_timer = NULL;
static uint32_t nmi_wd_last_tsf = 0;
static uint32_t nmi_wd_last_hb = 0;
static uint32_t nmi_wd_seen_us = 0;
static uint8_t nmi_handler_set = false;

#define MAC_TSF0_LO                 (*(volatile uint32_t*) 0x3FF21004)
#define MAC_TSF0_HI                 (*(volatile uint32_t*) 0x3FF21008)
#define MAC_TIMER0_CTRL             (*(volatile uint32_t*) 0x3FF21098)
#define MAC_TIMER0_TRIGGER_LO       (*(volatile uint32_t*) 0x3FF2109C)
#define MAC_TIMER0_TRIGGER_HI       (*(volatile uint32_t*) 0x3FF210A0)
#define MAC_TIMER0_ENABLE           (0x80000000)

// MAC timer 0 counter (TSF0), us. Low word only: all MAC times used here are
// within a few periods of now, so wrapping 32-bit math is exact
static inline __attribute__((always_inline)) uint32_t nmi_mac_now(void) {
    return MAC_TSF0_LO;
}

static inline __attribute__((always_inline)) uint32_t nmi_ccount(void) {
    uint32_t r;
    __asm__ __volatile__("rsr %0, ccount" : "=a"(r));
    return r;
}

// CCOUNT runs at 160 MHz while HAA overclocks for HomeKit pairing
static inline __attribute__((always_inline)) uint32_t nmi_cpu_shift(void) {
    return (DPORT.CPU_CLOCK & DPORT_CPU_CLOCK_X2) ? 1 : 0;
}

// Signed a - b of two MAC times
static inline __attribute__((always_inline)) int32_t nmi_tsf_diff(const uint32_t a, const uint32_t b) {
    return (int32_t) (a - b);
}

// Arm MAC timer 0 for a MAC time near now. NMI must be masked (NMI handler or nmi_lock)
static void IRAM __attribute__((noinline)) nmi_arm_at(const uint32_t target) {
    uint32_t high = MAC_TSF0_HI;
    uint32_t low = MAC_TSF0_LO;
    if (MAC_TSF0_HI != high) {
        high = MAC_TSF0_HI;
        low = MAC_TSF0_LO;
    }

    // High word of the 64-bit trigger, when target is across a low word wrap
    if ((int32_t) (target - low) >= 0) {
        if (target < low) {
            high++;
        }
    } else if (target > low) {
        high--;
    }

    MAC_TIMER0_TRIGGER_LO = target;
    MAC_TIMER0_TRIGGER_HI = high;
    MAC_TIMER0_CTRL |= MAC_TIMER0_ENABLE;
}

static inline __attribute__((always_inline)) void nmi_spin_cc(const uint32_t start, const uint32_t cycles) {
    while ((uint32_t) (nmi_ccount() - start) < cycles);
}

static inline __attribute__((always_inline)) void nmi_spin_until(const uint32_t target, const uint32_t shift) {
    const int32_t rem = nmi_tsf_diff(target, nmi_mac_now());
    if (rem > 0 && rem <= NMI_BUSY_US) {
        nmi_spin_cc(nmi_ccount(), ((uint32_t) rem * 80) << shift);
    }
}

// Second segment state ("B" = inverted)
static inline __attribute__((always_inline)) void nmi_write_b(const adv_pwm_channel_t* ch) {
    if (ch->inverted) {
        GPIO.OUT_SET = BIT(ch->gpio);
    } else {
        GPIO.OUT_CLEAR = BIT(ch->gpio);
    }
}

static void IRAM nmi_period_start(const uint32_t shift) {
    const uint32_t period_us = adv_pwm_config->period_us;
    const uint32_t now = nmi_mac_now();

    // More than one period behind (stall or MAC time jump): resync, don't replay
    int32_t start_late = nmi_tsf_diff(now, nmi_next_grid);
    const unsigned int resync = (start_late > (int32_t) period_us);
    if (resync) {
        nmi_next_grid = now;
    }
    nmi_next_grid += period_us;

    nmi_cycle = (nmi_cycle + 1) & 7;
    nmi_heartbeat++;

    uint32_t set_mask = 0;
    uint32_t clr_mask = 0;

    adv_pwm_channel_t* shorts[NMI_MAX_CHANNELS];
    uint32_t short_cc[NMI_MAX_CHANNELS];
    unsigned int n_short = 0;

    adv_pwm_channel_t* ch = adv_pwm_config->adv_pwm_channels;
    while (ch) {
        const uint32_t duty = ch->duty[nmi_cycle];
        const uint32_t mask = BIT(ch->gpio);
        ch->pending = false;
        ch->short_second = false;

        if (resync) {
            ch->adj_us = 0;
        } else if (ch->inverted && ch->in_second && start_late > 0) {
            // Light-carrying second segment ran long: lengthen next first segment
            ch->adj_us -= start_late;
            if (ch->adj_us < -(int32_t) period_us) {
                ch->adj_us = -(int32_t) period_us;
            }
        }
        ch->in_second = false;

        if (duty == 0) {
            if (ch->inverted) {
                set_mask |= mask;
            } else {
                clr_mask |= mask;
            }

        } else {
            if (ch->inverted) {
                clr_mask |= mask;
            } else {
                set_mask |= mask;
            }

            if (duty < UINT16_MAX) {
                // First segment, corrected by the late edge debt
                const uint32_t seg_full = ch->seg_us[nmi_cycle];
                int32_t seg_i = (int32_t) seg_full - ch->adj_us;
                if (seg_i < 0) {
                    seg_i = 0;
                } else if (seg_i > (int32_t) period_us) {
                    seg_i = (int32_t) period_us;
                }
                ch->adj_us -= (int32_t) seg_full - seg_i;
                const uint32_t seg_us = (uint32_t) seg_i;
                const int32_t cc_i = (int32_t) ch->seg_cc80[nmi_cycle] + (seg_i - (int32_t) seg_full) * 80;
                const uint32_t seg_cc = (cc_i > 0) ? (uint32_t) cc_i : 0;

                const uint32_t second_us = period_us - seg_us;
                ch->second_us = second_us;

                if (seg_us <= NMI_BUSY_US && n_short < NMI_MAX_CHANNELS) {
                    // Short first segment: generated below, exact width
                    shorts[n_short] = ch;
                    short_cc[n_short] = seg_cc << shift;
                    n_short++;

                } else if (second_us <= NMI_BUSY_US) {
                    // Short second segment: next period starts exactly
                    // second_us after this edge really happens
                    ch->edge_abs = nmi_next_grid - second_us;
                    ch->short_second = true;
                    ch->pending = true;

                } else if (ch->inverted) {
                    // Light-carrying second segment: anchor to period end
                    ch->edge_abs = nmi_next_grid - second_us;
                    ch->pending = true;

                } else {
                    ch->edge_abs = now + seg_us;
                    ch->pending = true;
                }
            }
        }

        ch = ch->next;
    }

    GPIO.OUT_SET = set_mask;
    GPIO.OUT_CLEAR = clr_mask;
    const uint32_t c0 = nmi_ccount();

    // Short pulses, shortest first
    while (n_short > 0) {
        unsigned int min_i = 0;
        for (unsigned int i = 1; i < n_short; i++) {
            if (short_cc[i] < short_cc[min_i]) {
                min_i = i;
            }
        }

        nmi_spin_cc(c0, short_cc[min_i]);
        nmi_write_b(shorts[min_i]);

        n_short--;
        shorts[min_i] = shorts[n_short];
        short_cc[min_i] = short_cc[n_short];
    }
}

static void IRAM nmi_pwm_handler(void) {
    if (!nmi_active) {
        nmi_heartbeat++;    // Probe: MAC timer NMI works
        return;
    }

    const uint32_t shift = nmi_cpu_shift();

    for (unsigned int guard = 0; guard <= NMI_MAX_CHANNELS; guard++) {
        // Next event: earliest pending edge, or next period start
        uint32_t event = nmi_next_grid;
        adv_pwm_channel_t* event_ch = NULL;

        adv_pwm_channel_t* ch = adv_pwm_config->adv_pwm_channels;
        while (ch) {
            if (ch->pending && nmi_tsf_diff(ch->edge_abs, event) < 0) {
                event = ch->edge_abs;
                event_ch = ch;
            }
            ch = ch->next;
        }

        const int32_t dt = nmi_tsf_diff(event, nmi_mac_now());
        if (dt > NMI_BUSY_US) {
            nmi_arm_at(event);
            return;
        }

        nmi_spin_until(event, shift);

        if (event_ch) {
            nmi_write_b(event_ch);
            event_ch->pending = false;

            const uint32_t edge_now = nmi_mac_now();
            if (event_ch->short_second) {
                const uint32_t start = edge_now + event_ch->second_us;
                if (nmi_tsf_diff(start, nmi_next_grid) > 0) {
                    nmi_next_grid = start;
                }
            } else {
                // Late edge stretched the first segment: repay next period
                event_ch->in_second = true;
                int32_t late = nmi_tsf_diff(edge_now, event_ch->edge_abs);
                if (late > (int32_t) event_ch->second_us) {
                    late = (int32_t) event_ch->second_us;
                }
                if (late > 0) {
                    const int32_t cap = (int32_t) adv_pwm_config->period_us;
                    const int32_t d = event_ch->adj_us + late;
                    event_ch->adj_us = (d > cap) ? cap : d;
                }
            }
        } else {
            nmi_period_start(shift);
        }
    }

    nmi_arm_at(nmi_mac_now() + NMI_BUSY_US);
}

static void nmi_lock(void) {
    vPortEnterCritical();
    do {
        DPORT.DPORT0 &= 0xFFFFFFE0;
    } while (DPORT.DPORT0 & 1);
}

static void nmi_unlock(void) {
    DPORT.DPORT0 = (DPORT.DPORT0 & 0xFFFFFFE0) | 1;
    vPortExitCritical();
}

static void nmi_calc_channel(adv_pwm_channel_t* ch) {
    const uint32_t period_us = adv_pwm_config->period_us;
    for (unsigned int i = 0; i < 8; i++) {
        const uint64_t prod = (uint64_t) ch->duty[i] * period_us;
        ch->seg_us[i] = (uint32_t) ((prod + (UINT16_MAX >> 1)) / UINT16_MAX);
        ch->seg_cc80[i] = (uint32_t) ((prod * 80 + (UINT16_MAX >> 1)) / UINT16_MAX);
    }
}

static bool nmi_capable(void) {
    // period_us 0: frequency out of NMI engine range
    if (adv_pwm_config->zc_status != 0 || adv_pwm_config->period_us == 0) {
        return false;
    }

    unsigned int n = 0;
    adv_pwm_channel_t* ch = adv_pwm_config->adv_pwm_channels;
    while (ch) {
        if (ch->gpio >= 16) {
            return false;
        }
        n++;
        ch = ch->next;
    }

    return n > 0 && n <= NMI_MAX_CHANNELS;
}

static void frc1_halt(void) {
    timer_set_interrupts(FRC1, false);
    timer_set_run(FRC1, false);
}

static void frc1_run(void) {
    adv_pwm_config->current_duty = 0;
    timer_set_load(FRC1, 1);
    timer_set_reload(FRC1, false);
    timer_set_interrupts(FRC1, true);
    timer_set_run(FRC1, true);
}

static void nmi_halt(void) {
    nmi_lock();
    nmi_active = false;
    MAC_TIMER0_CTRL &= ~MAC_TIMER0_ENABLE;
    nmi_unlock();
}

static void nmi_run(void) {
    nmi_lock();
    if (!nmi_handler_set) {
        sdk_wDev_MacTimSetFunc(nmi_pwm_handler);
        nmi_handler_set = true;
    }

    adv_pwm_channel_t* ch = adv_pwm_config->adv_pwm_channels;
    while (ch) {
        ch->pending = false;
        ch->adj_us = 0;
        ch->in_second = false;
        ch = ch->next;
    }
    const uint32_t now = nmi_mac_now();
    nmi_next_grid = now + 100;
    nmi_active = true;
    nmi_arm_at(now + 80);
    nmi_unlock();
}

static void engine_select(const uint8_t new_engine) {
    if (engine == new_engine) {
        return;
    }

    if (engine == ENGINE_FRC1) {
        frc1_halt();
    } else if (engine == ENGINE_NMI) {
        nmi_halt();
    }

    engine = new_engine;

    if (engine == ENGINE_FRC1) {
        frc1_run();
    } else if (engine == ENGINE_NMI) {
        nmi_run();
    }
}

static void nmi_watchdog(TimerHandle_t xTimer) {
    if (!adv_pwm_config->is_running) {
        return;
    }

    if (!nmi_capable()) {
        engine_select(ENGINE_FRC1);
        return;
    }

    // NMI handler ran since last check
    const uint32_t hb = nmi_heartbeat;
    const bool nmi_seen = (hb != nmi_wd_last_hb);
    nmi_wd_last_hb = hb;

    const uint32_t now_us = sdk_system_get_time();
    if (nmi_seen) {
        nmi_wd_seen_us = now_us;
    }

    // MAC timer is usable only while the Wi-Fi MAC counter runs
    const uint32_t tsf = nmi_mac_now();
    const bool tsf_runs = (tsf != nmi_wd_last_tsf);
    nmi_wd_last_tsf = tsf;

    if (engine != ENGINE_NMI) {
        if (nmi_seen) {
            engine_select(ENGINE_NMI);
        } else if (tsf_runs) {
            // Probe the MAC timer NMI; FRC1 keeps running meanwhile
            nmi_lock();
            if (!nmi_handler_set) {
                sdk_wDev_MacTimSetFunc(nmi_pwm_handler);
                nmi_handler_set = true;
            }
            nmi_arm_at(tsf + 100);
            nmi_unlock();
        }
        return;
    }

    if ((now_us - nmi_wd_seen_us) > (adv_pwm_config->period_us * 2)) {
        // NMI stopped (e.g. MAC time jumped back or stopped): back to FRC1 until it works again
        engine_select(ENGINE_FRC1);
        nmi_wd_last_hb = nmi_heartbeat;
    }
}

#endif  // ADV_PWM_NMI

void adv_pwm_start() {
    if (!adv_pwm_config->is_running) {
#ifdef ESP_PLATFORM
        gptimer_alarm_config_t alarm_config = {
            .alarm_count = 1,
        };
        gptimer_set_alarm_action(adv_pwm_config->gptimer, &alarm_config);
        gptimer_set_raw_count(adv_pwm_config->gptimer, 0);
        gptimer_start(adv_pwm_config->gptimer);
#elif defined(ADV_PWM_NMI)
        // Start on FRC1; the watchdog moves to the NMI engine once the MAC timer NMI works
        engine = ENGINE_NONE;
        engine_select(ENGINE_FRC1);

        if (!nmi_wd_timer) {
            nmi_wd_timer = xTimerCreate("PWMW", pdMS_TO_TICKS(NMI_WATCHDOG_MS), pdTRUE, NULL, nmi_watchdog);
        }
        nmi_wd_last_tsf = nmi_mac_now();
        nmi_wd_last_hb = nmi_heartbeat;
        if (nmi_wd_timer) {
            xTimerStart(nmi_wd_timer, 0);
        }
#else
        timer_set_load(FRC1, 1);
        timer_set_reload(FRC1, false);
        timer_set_interrupts(FRC1, true);
        timer_set_run(FRC1, true);
#endif
        
        adv_pwm_config->is_running = true;
    }
}

void adv_pwm_stop() {
    if (adv_pwm_config->is_running) {
#ifdef ESP_PLATFORM
        gptimer_stop(adv_pwm_config->gptimer);
#elif defined(ADV_PWM_NMI)
        adv_pwm_config->is_running = false;     // Watchdog does nothing from now
        if (nmi_wd_timer) {
            xTimerStop(nmi_wd_timer, 0);
        }
        engine_select(ENGINE_NONE);
#else
        timer_set_interrupts(FRC1, false);
        timer_set_run(FRC1, false);
#endif
        
        adv_pwm_config->current_duty = 0;
        adv_pwm_config->cycle = 0;
        
        adv_pwm_channel_t* adv_pwm_channel = adv_pwm_config->adv_pwm_channels;
        while (adv_pwm_channel) {
            gpio_write(adv_pwm_channel->gpio, adv_pwm_channel->inverted);
            adv_pwm_channel = adv_pwm_channel->next;
        }
        
        adv_pwm_config->is_running = false;
    }
}

static void adv_pwm_init(const unsigned int mode) {
    if (!adv_pwm_config) {
        adv_pwm_config = calloc(1, sizeof(adv_pwm_config_t));

#ifdef ESP_PLATFORM
        gptimer_config_t timer_config = {
            .clk_src = GPTIMER_CLK_SRC_DEFAULT,
            .direction = GPTIMER_COUNT_UP,
            .resolution_hz = ADV_PWM_TIMER_RESOLUTION,
        };
        
        gptimer_new_timer(&timer_config, &adv_pwm_config->gptimer);
        gptimer_event_callbacks_t cbs = {
            .on_alarm = adv_pwm_worker,
        };
        gptimer_register_event_callbacks(adv_pwm_config->gptimer, &cbs, NULL);
        gptimer_enable(adv_pwm_config->gptimer);
#else
        _xt_isr_attach(INUM_TIMER_FRC1, adv_pwm_worker, NULL);
#endif
        
        if (mode == 0) {
            adv_pwm_set_freq(ADV_PWM_FREQUENCY_DEFAULT);
        }
    }
}

void adv_pwm_set_freq(const uint16_t freq) {
    adv_pwm_init(1);
    
    const unsigned int pwm_was_running = adv_pwm_config->is_running;
    adv_pwm_stop();
    
#ifdef ESP_PLATFORM
    adv_pwm_config->max_load = ADV_PWM_TIMER_RESOLUTION / freq;
#else
    //timer_set_frequency(FRC1, freq);
    const timer_clkdiv_t timer_clkdiv = freq > 100 ? TIMER_CLKDIV_16 : TIMER_CLKDIV_256;
    timer_set_divider(FRC1, timer_clkdiv);
    const uint32_t counts = timer_freq_to_count(FRC1, freq, timer_clkdiv);
    adv_pwm_config->max_load = counts;
    timer_set_load(FRC1, counts);

#ifdef ADV_PWM_NMI
    adv_pwm_config->period_us = (freq >= NMI_FREQ_MIN && freq <= NMI_FREQ_MAX) ? (1000000 / freq) : 0;
    adv_pwm_channel_t* ch = adv_pwm_config->adv_pwm_channels;
    while (ch) {
        nmi_calc_channel(ch);
        ch = ch->next;
    }
#endif
#endif
    
    if (pwm_was_running) {
        adv_pwm_start();
    }
}

void adv_pwm_set_dithering(const uint8_t gpio, const uint16_t dithering) {
    adv_pwm_channel_t* adv_pwm_channel = adv_pwm_channel_find_by_gpio(gpio);
    if (adv_pwm_channel) {
        adv_pwm_channel->dithering = dithering;
    }
}

void adv_pwm_set_duty(const uint8_t gpio, uint16_t duty) {
    adv_pwm_channel_t* adv_pwm_channel = adv_pwm_channel_find_by_gpio(gpio);
    if (adv_pwm_channel) {
        if (adv_pwm_channel->leading) {
            duty = UINT16_MAX - duty;
        }
        
        unsigned int _dithering = adv_pwm_channel->dithering;
        
        if (_dithering == 0 || duty == 0 || duty == UINT16_MAX) {
            for (unsigned int i = 0; i < 8; i++) {
                adv_pwm_channel->duty[i] = duty;
            }
        } else {
            if (duty >= (UINT16_MAX - _dithering)) {
                _dithering = UINT16_MAX - duty;
            } else if (duty <= _dithering) {
                _dithering = 0;
            } else {
                _dithering = _dithering * duty / UINT16_MAX;
            }

            adv_pwm_channel->duty[0] = duty + _dithering;
            adv_pwm_channel->duty[1] = duty + (_dithering >> 1);
            adv_pwm_channel->duty[2] = duty;
            adv_pwm_channel->duty[3] = duty - (_dithering >> 1);
            adv_pwm_channel->duty[4] = duty - _dithering;
            
            for (unsigned int i = 5; i < 8; i++) {
                adv_pwm_channel->duty[i] = adv_pwm_channel->duty[8 - i];
            }
        }

#ifdef ADV_PWM_NMI
        nmi_calc_channel(adv_pwm_channel);
#endif
    }
}

void adv_pwm_new_channel(const uint8_t gpio, const bool inverted, const bool leading, const uint16_t dithering, const uint16_t duty) {
    adv_pwm_init(0);
    
    if (!adv_pwm_channel_find_by_gpio(gpio)) {
        const unsigned int is_running = adv_pwm_config->is_running;
        if (is_running) {
            adv_pwm_stop();
        }
        
        adv_pwm_channel_t* adv_pwm_channel = calloc(1, sizeof(adv_pwm_channel_t));
        
        adv_pwm_channel->gpio = gpio;
        adv_pwm_channel->leading = leading;
        adv_pwm_channel->inverted = inverted ^ leading;
        adv_pwm_channel->dithering = dithering;
        
        adv_pwm_channel->next = adv_pwm_config->adv_pwm_channels;
        adv_pwm_config->adv_pwm_channels = adv_pwm_channel;
        
        adv_pwm_set_duty(gpio, duty);
        
        if (is_running) {
            adv_pwm_start();
        }
    }
}

void adv_pwm_set_zc_gpio(const uint8_t gpio, const uint8_t int_type) {
    adv_pwm_init(0);
    
    adv_pwm_config->zc_status = 1;
    
#ifdef ESP_PLATFORM
    gpio_install_isr_service(0);
    gpio_set_intr_type(gpio, int_type);
    gpio_isr_handler_add(gpio, zero_crossing_interrupt, NULL);
    gpio_intr_enable(gpio);
#else
    gpio_set_interrupt(gpio, int_type, zero_crossing_interrupt);
#endif
}
