/* Unregistering a callback, or disabling its pin, must not return while
 * that callback is still running: the caller goes on to tear down what
 * the callback uses (a queue, a mutex, the pin structure itself).
 *
 * The callback here holds the line for 300 ms. The main thread waits
 * until it has entered, then unregisters (round 1) or disables the pin
 * (round 2), and checks the callback had already returned. A third
 * round has the callback disable its own pin, which must not wait on
 * itself: a hang there is caught by the runner's timeout.
 *
 * Each round passes its number to its callback, which records it on
 * entry and exit: a callback left over from an earlier round, finishing
 * late, must not make a later round look waited for.
 *
 * A second pin, line 1, stays enabled throughout: disabling the last
 * pin of a controller joins its interrupt thread, which would wait for
 * the callback anyway and hide a disable that does not. */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdatomic.h>
#include <stdint.h>
#include "bitters.h"
#include "bitters/gpio.h"

static atomic_int entered = 0;
static atomic_int left    = 0;

static void slow_cb(bitters_gpio_pin_t *p, void *a) {
    (void)p;
    atomic_store(&entered, (int)(intptr_t)a);
    usleep(300000);
    atomic_store(&left, (int)(intptr_t)a);
}

static void self_disable_cb(bitters_gpio_pin_t *p, void *a) {
    atomic_store(&entered, (int)(intptr_t)a);
    bitters_gpio_pin_disable(p);
    atomic_store(&left, (int)(intptr_t)a);
}

static void drive(int line, int v) {
    char c[160];
    snprintf(c, sizeof c, "echo %d > /sys/kernel/debug/gpio-mockup/%s/%d",
             v, getenv("BH_CHIP"), line);
    if (system(c)) { }
}

/* Enable line 0 with cb, raise an edge and wait for cb to enter */
static int start(bitters_gpio_pin_t *pin, bitters_gpio_irq_cb_t cb, int round) {
    bitters_gpio_cfg_t cfg = { .label = "bh-quiesce",
                               .dir = BITTERS_GPIO_DIR_INPUT,
                               .interrupt = BITTERS_GPIO_INTERRUPT_RISING_EDGE };
    drive(0, 0);
    BITTERS_GPIO_PIN_INIT(pin, getenv("BH_CHIP"), 0);
    if (bitters_gpio_pin_enable(pin, &cfg) < 0) return -1;
    atomic_store(&entered, 0);
    atomic_store(&left, 0);
    if (bitters_gpio_irq_callback(pin, cb, (void *)(intptr_t)round) < 0)
        return -1;
    usleep(100000);
    drive(0, 1);
    for (int i = 0; i < 200 && atomic_load(&entered) != round; i++)
        usleep(5000);
    return (atomic_load(&entered) == round) ? 0 : -1;
}

int main(void) {
    bitters_gpio_pin_t A, keep;
    bitters_gpio_cfg_t keep_cfg = { .label = "bh-keep",
                                    .dir = BITTERS_GPIO_DIR_INPUT };
    int fail = 0;

    if (bitters_gpio_init() < 0) return 1;
    BITTERS_GPIO_PIN_INIT(&keep, getenv("BH_CHIP"), 1);
    if (bitters_gpio_pin_enable(&keep, &keep_cfg) < 0) return 1;

    if (start(&A, slow_cb, 1) < 0) { printf("round 1: no callback\n"); return 1; }
    bitters_gpio_irq_callback(&A, NULL, NULL);
    if (atomic_load(&left) != 1) {
        printf("unregister returned while the callback was running\n");
        fail = 1;
    }
    bitters_gpio_pin_disable(&A);

    if (start(&A, slow_cb, 2) < 0) { printf("round 2: no callback\n"); return 1; }
    bitters_gpio_pin_disable(&A);
    if (atomic_load(&left) != 2) {
        printf("disable returned while the callback was running\n");
        fail = 1;
    }

    if (start(&A, self_disable_cb, 3) < 0) { printf("round 3: no callback\n"); return 1; }
    for (int i = 0; i < 200 && atomic_load(&left) != 3; i++)
        usleep(5000);
    if (atomic_load(&left) != 3) {
        printf("a callback disabling its own pin did not return\n");
        fail = 1;
    }

    bitters_gpio_pin_disable(&keep);
    return fail;
}
