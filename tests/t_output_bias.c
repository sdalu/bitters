/* cfg.bias on an output line. An open-drain line that is released is an
 * input as far as the pin is concerned, so its pull decides the level it
 * rests at; a bias accepted in the config and not passed to the kernel
 * leaves the line wherever it last was. Uses a gpio-mockup chip, which
 * has no hardware open drain: the kernel emulates it, and a line enabled
 * released is an input. The mockup shows a pull only when the kernel
 * configures it, which is at enable: a release by pin_write(1) is a bare
 * direction change and the mockup keeps the last value, where a real pad
 * keeps its pull. So each case is a line left at the opposite level,
 * enabled released, that must come to rest at its pull. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "bitters.h"
#include "bitters/gpio.h"

static int bad = 0;

static void drive(int line, int v) {
    char c[192];
    snprintf(c, sizeof c, "echo %d > /sys/kernel/debug/gpio-mockup/%s/%d",
             v, getenv("BH_CHIP"), line);
    if (system(c)) { }
}
static int observe(int line) {          /* what the mockup chip actually holds */
    char p[192], buf[16]; FILE *f; int v = -1;
    snprintf(p, sizeof p, "/sys/kernel/debug/gpio-mockup/%s/%d", getenv("BH_CHIP"), line);
    if ((f = fopen(p, "r")) == NULL) return -1;
    if (fgets(buf, sizeof buf, f)) v = atoi(buf);
    fclose(f); return v;
}
static void expect(const char *what, int got, int want) {
    printf("  %-44s got %d, want %d %s\n", what, got, want,
           got == want ? "" : " <-- MISMATCH");
    if (got != want) bad = 1;
}
int main(void) {
    bitters_gpio_pin_t up, down;
    bitters_gpio_cfg_t cup   = { .label = "bh-od-up",   .dir = BITTERS_GPIO_DIR_OUTPUT,
                                 .mode = BITTERS_GPIO_MODE_OPEN_DRAIN,
                                 .bias = BITTERS_GPIO_BIAS_PULL_UP,   .defval = 1 };
    bitters_gpio_cfg_t cdown = { .label = "bh-od-down", .dir = BITTERS_GPIO_DIR_OUTPUT,
                                 .mode = BITTERS_GPIO_MODE_OPEN_DRAIN,
                                 .bias = BITTERS_GPIO_BIAS_PULL_DOWN, .defval = 1 };
    const char *chip = getenv("BH_CHIP");
    if (!chip || !*chip) { printf("need BH_CHIP\n"); return 77; }
    if (bitters_gpio_init() < 0) return 1;

    /* ---- pull-up: a line left low, released at enable, must rise ---- */
    drive(2, 0); usleep(50000);
    BITTERS_GPIO_PIN_INIT(&up, chip, 2);
    if (bitters_gpio_pin_enable(&up, &cup) < 0) { printf("enable pull-up failed\n"); return 1; }
    expect("pull-up: line released at enable rests high", observe(2), 1);
    /* and the open drain still pulls it low */
    expect("pull-up: pin_write(0) return code", bitters_gpio_pin_write(&up, 0), 0);
    expect("pull-up: line pulled low", observe(2), 0);

    /* ---- pull-down: a line left high, released at enable, must fall ---- */
    drive(3, 1); usleep(50000);
    BITTERS_GPIO_PIN_INIT(&down, chip, 3);
    if (bitters_gpio_pin_enable(&down, &cdown) < 0) { printf("enable pull-down failed\n"); return 1; }
    expect("pull-down: line released at enable rests low", observe(3), 0);

    bitters_gpio_pin_disable(&up);
    bitters_gpio_pin_disable(&down);
    printf("output bias: %s\n", bad ? "FAILED" : "ok");
    return bad;
}
