#include <stdio.h>
#include "pico/stdlib.h"
#include "pico/util/queue.h"
#include "hardware/gpio.h"
#include "hardware/pwm.h"
#include "hardware/timer.h"

// GPIO connected to the Geiger counter's pulse output.
#define GEIGER_PIN 20

// PWM slice used purely as a free-running 16-bit counter. No pin is routed to
// it, so any slice that is not otherwise in use will do.
#define COUNTER_SLICE 0

// Edges closer together than this are treated as ringing on the pulse line
// rather than a second particle. Keep it below the tube's dead time.
#define MIN_PULSE_SPACING_US 100

// Repetition count test (NIST SP 800-90B section 4.4.1). With 16-bit samples,
// three identical values in a row happen by chance about once in 2^32 pulses,
// so a run this long means the counter or the pulse input is stuck.
#define REPETITION_CUTOFF 3

// Samples waiting to be sent to the host.
#define SAMPLE_QUEUE_LENGTH 64

static queue_t sample_queue;

// Counters for debugging with a probe. They are not sent over serial, so the
// output stays a plain stream of '0' and '1' characters.
static volatile uint32_t rejected_edges = 0;
static volatile uint32_t dropped_samples = 0;
static volatile uint32_t health_failures = 0;

static void geiger_irq(uint gpio, uint32_t events)
{
    // Read the counter before anything else. The delay from the pulse edge to
    // this line is close to constant, so it shifts every sample by the same
    // amount and does not affect the distribution.
    uint16_t sample = pwm_get_counter(COUNTER_SLICE);

    static uint32_t last_edge_us = 0;
    static bool have_last_edge = false;

    uint32_t now_us = time_us_32();
    if (have_last_edge && (uint32_t)(now_us - last_edge_us) < MIN_PULSE_SPACING_US) {
        rejected_edges++;
        return;
    }
    last_edge_us = now_us;
    have_last_edge = true;

    if (!queue_try_add(&sample_queue, &sample)) {
        dropped_samples++;
    }
}

static void init(void)
{
    stdio_init_all();

    queue_init(&sample_queue, sizeof(uint16_t), SAMPLE_QUEUE_LENGTH);

    // Free-running hardware counter: clocked straight from the system clock
    // with no divider, wrapping at 0xFFFF. At 125 MHz it wraps about every
    // 524 microseconds, and unlike a software counter it never pauses for
    // interrupts or USB servicing.
    pwm_config config = pwm_get_default_config();
    pwm_config_set_clkdiv_int(&config, 1);
    pwm_config_set_wrap(&config, 0xFFFF);
    pwm_init(COUNTER_SLICE, &config, true);

    gpio_init(GEIGER_PIN);
    gpio_set_dir(GEIGER_PIN, GPIO_IN);
    gpio_pull_down(GEIGER_PIN);

    gpio_set_irq_enabled_with_callback(GEIGER_PIN, GPIO_IRQ_EDGE_RISE,
        true, &geiger_irq);
}

int main(void)
{
    init();

    uint16_t last_sample = 0;
    uint32_t repeat_count = 0;

    while (true) {
        uint16_t sample;
        queue_remove_blocking(&sample_queue, &sample);

        // Repetition count test: stop emitting while the same value keeps
        // coming back, and resume as soon as it changes.
        if (repeat_count > 0 && sample == last_sample) {
            repeat_count++;
        } else {
            last_sample = sample;
            repeat_count = 1;
        }
        if (repeat_count >= REPETITION_CUTOFF) {
            health_failures++;
            continue;
        }

        // Send the sample as 16 binary digits, most significant bit first.
        char digits[17];
        for (int i = 0; i < 16; i++) {
            digits[i] = ((sample >> (15 - i)) & 1) ? '1' : '0';
        }
        digits[16] = '\0';
        printf("%s", digits);
        stdio_flush();
    }
}
