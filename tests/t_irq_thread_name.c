/* The IRQ thread names itself: without it, it shows its creator's name. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "bitters.h"
#include "bitters/gpio.h"
/* the name is a build option; an empty one means the default */
#ifndef BITTERS_GPIO_IRQ_THREAD_NAME
#define EXPECT "bitters_irq"
#else
#define EXPECT (sizeof(BITTERS_GPIO_IRQ_THREAD_NAME) > 1 ? BITTERS_GPIO_IRQ_THREAD_NAME : "bitters_irq")
#endif
static char seen[16] = "";
static volatile int hits = 0;
static void cb(bitters_gpio_pin_t *p, void *a) {
    (void)p; (void)a;
    if (hits++ == 0)
        pthread_getname_np(pthread_self(), seen, sizeof seen);
}
static void drive(int line, int v) {
    char c[160];
    snprintf(c, sizeof c, "echo %d > /sys/kernel/debug/gpio-mockup/%s/%d", v, getenv("BH_CHIP"), line);
    if (system(c)) { }
}
int main(void) {
    /* a creator with a name of its own, which the thread must not show */
    pthread_setname_np(pthread_self(), "t_creator");
    bitters_gpio_pin_t A;
    bitters_gpio_cfg_t cfg = { .label = "bh-A", .dir = BITTERS_GPIO_DIR_INPUT,
                               .interrupt = BITTERS_GPIO_INTERRUPT_BOTH_EDGE };
    BITTERS_GPIO_PIN_INIT(&A, getenv("BH_CHIP"), 0);
    if (bitters_gpio_init() < 0) return 1;
    if (bitters_gpio_pin_enable(&A, &cfg) < 0) return 1;
    if (bitters_gpio_irq_callback(&A, cb, NULL) < 0) return 1;
    drive(0, 0); usleep(300000); drive(0, 1); usleep(300000);
    bitters_gpio_pin_disable(&A);
    printf("callback thread name = \"%s\" (expect \"%s\")\n", seen, EXPECT);
    return hits > 0 && strcmp(seen, EXPECT) == 0 ? 0 : 1;
}
