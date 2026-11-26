/*
 * Copyright (c) 2019,2026
 * Stephane D'Alu, Inria Chroma / Inria Agora, INSA Lyon, CITI Lab.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <sched.h>
#include <sys/mman.h>
#include <errno.h>
#include <string.h>
#if defined(BITTERS_WITH_THREADS)
#include <pthread.h>
#endif

#include "bitters.h"
#include "bitters/version.h"
#include "bitters/gpio.h"
#include "bitters/spi.h"
#include "bitters/i2c.h"

/* Which subsystems this build has: BITTERS_WITH_GPIO, _SPI and _I2C, the
 * same macros the headers above are guarded by, so the declaration and the
 * call cannot disagree -- guard the header and forget the call, and this
 * file stops compiling.
 *
 * That is what lets a vendored tree leave a subsystem out: a call from
 * here is a reference that drags the source in whether or not the call
 * ever runs.
 */

/* What this library is, as opposed to what the caller's headers said it
 * was. Both halves come from include/bitters/version.h: the release is
 * written there, and the git part is empty there and passed on the
 * command line by the Makefile, so a build between releases reports the
 * commit it was made from and a release reports the release alone.
 */
const char *
bitters_version(void)
{
    return BITTERS_VERSION_STRING BITTERS_VERSION_GIT;
}


int
bitters_init(void)
{
    int rc = 0;

    /* Allows calling init multiple times, also concurrently: without
     * the lock, two first-time callers would both run the subsystem
     * inits, and the gpio signal-handler setup would mistake its own
     * sibling for a conflicting third-party handler */
    static unsigned int initialized = 0;
#if defined(BITTERS_WITH_THREADS)
    static pthread_mutex_t initialized_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&initialized_lock);
#endif
    if (initialized) { goto done; }

    /* Initialize the subsystems this build has (see above) */
#if defined(BITTERS_WITH_GPIO)
    if ((rc = bitters_gpio_init()) < 0)
	goto done;
#endif
#if defined(BITTERS_WITH_SPI)
    if ((rc = bitters_spi_init()) < 0)
	goto done;
#endif
#if defined(BITTERS_WITH_I2C)
    if ((rc = bitters_i2c_init()) < 0)
	goto done;
#endif

    /* Mark as initialized, only on success, so that a failed
     * initialization can be retried */
    initialized = 1;

    /* Job's done */
 done:
#if defined(BITTERS_WITH_THREADS)
    pthread_mutex_unlock(&initialized_lock);
#endif
    return rc;
}


int
bitters_reduced_latency(void) {
    int rc = 0;

    /* Change scheduler priority to be more "real-time", but below the
     * kernel's threaded interrupt handlers (FIFO 50): above them, a busy
     * caller would delay the very GPIO events it waits for */
    struct sched_param sp = {
        .sched_priority = BITTERS_REDUCED_LATENCY_PRIORITY,
    };
    if (sched_setscheduler(0, SCHED_FIFO, &sp) < 0)
	rc = -errno;

    /* Avoid swapping by locking page in memory
     * (still attempted even if the scheduler change failed) */
    if (mlockall(MCL_CURRENT | MCL_FUTURE) < 0 && rc == 0)
	rc = -errno;

    return rc;
}
