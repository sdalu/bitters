/*
 * Copyright (c) 2019-2020,2024-2026
 * Stephane D'Alu, Inria Chroma / Inria Agora, INSA Lyon, CITI Lab.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* DOC:
 * https://lwn.net/ml/linux-kernel/20240115004847.22369-2-warthog618@gmail.com/
 */

#if defined(BITTERS_WITH_GPIO_IRQ) && !defined(BITTERS_WITH_THREADS)
#error BITTERS_WITH_GPIO_IRQ requires BITTERS_WITH_THREADS
#endif

#ifndef _GNU_SOURCE
#error GNU extensions are required, please at -D_GNU_SOURCE to your compiler
#endif

#include <unistd.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>
#include <limits.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>

#include <string.h>
#include <errno.h>
#include <linux/gpio.h>

#include "bitters.h"
#include "bitters/gpio.h"

/* Compiling this file is what having GPIO means, so the two cannot be
 * asked for separately. Said here rather than left to the wall of errors
 * a header declaring nothing would produce. */
#if !defined(BITTERS_WITH_GPIO)
#  error "gpio.c needs -DBITTERS_WITH_GPIO: compiling it is what having GPIO means"
#endif
#include "queue.h"

#if defined(BITTERS_WITH_THREADS)
#include <pthread.h>
#endif
#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
#include <signal.h>
#endif




/*== Log & Assert helpers ==============================================*/

#if defined(BITTERS_GPIO_WITH_LOG)
#define BITTERS_GPIO_LOG(x, ...) 					\
    BITTERS_LOG("gpio: " x, ##__VA_ARGS__)
#else
#define BITTERS_GPIO_LOG(x, ...)
#endif

#if defined(BITTERS_GPIO_WITH_ASSERT)
#define BITTERS_GPIO_ASSERT(x)						\
    assert(x)
#else
#define BITTERS_GPIO_ASSERT(x)
#endif

#define BITTERS_GPIO_ASSERT_PIN(x)					\
    BITTERS_GPIO_ASSERT(((x) != NULL) &&				\
		((x)->id >= 0) && ((x)->id < 100) &&			\
		((x)->ctrl_devname != NULL))

#define BITTERS_GPIO_ASSERT_DIR(x)					\
    BITTERS_GPIO_ASSERT(((x) == BITTERS_GPIO_DIR_INPUT) ||		\
			((x) == BITTERS_GPIO_DIR_OUTPUT))

#define BITTERS_GPIO_ASSERT_INTERRUPT(x)				\
    BITTERS_GPIO_ASSERT(((x) == BITTERS_GPIO_INTERRUPT_DISABLED    ) ||	\
                        ((x) == BITTERS_GPIO_INTERRUPT_RISING_EDGE ) || \
                        ((x) == BITTERS_GPIO_INTERRUPT_FALLING_EDGE) || \
                        ((x) == BITTERS_GPIO_INTERRUPT_BOTH_EDGE   ))

#define BITTERS_GPIO_ASSERT_PIN_ASSOCIATED(pin)				\
    BITTERS_GPIO_ASSERT((pin != NULL) && (pin->ctrl != NULL))




/*== Macros ============================================================*/

/* Longest controller device name (an entry under /dev) handled,
 * NUL included */
#define BITTERS_GPIO_DEVNAME_SIZE	256

/* Separates the alternatives of a controller name, tried in order */
#define BITTERS_GPIO_CTRL_ALT		'|'

#define BITTERS_GPIO_ENSURE_INTERRUPT_PIN(pin)				\
    do {								\
	if (! (pin->flags & GPIO_PIN_FLAG_INTERRUPT)) {			\
	    return -EINVAL;						\
	}								\
    } while(0)


/*== Structures ========================================================*/

struct bitters_gpio_ctrl {
    LIST_ENTRY(bitters_gpio_ctrl) entries; /* link list entry		*/
    char *name;			   	/* gpio device name		*/
    int   fd;				/* file descriptor on device	*/
    int   refcount;			/* number of pin associated	*/
#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
    pthread_t irq_thread;		// thread for "irq" processing
    pthread_mutex_t irq_lock;		// protects fds/pins/irq_cb*
    int   shutdown;			// irq thread shutdown request
					//  (1: join, 2: self-release)
    int   lines;			// controller pin count
    struct pollfd *fds;			// shared table, under irq_lock
    struct pollfd *pfds;		// irq thread's private snapshot
    bitters_gpio_pin_t **pins;
    bitters_gpio_pin_t *cb_running;	// pin whose callback runs, or NULL
    unsigned long cb_seq;		// callbacks started so far
    pthread_cond_t cb_done;		// a callback returned
#endif
};




/*== Local variables ===================================================*/

static LIST_HEAD(, bitters_gpio_ctrl) bitters_gpio_ctrls =
    LIST_HEAD_INITIALIZER(bitters_gpio_ctrls);

#if defined(BITTERS_WITH_THREADS)
/* Protects the controller list and the per-controller refcount
 * (irq_lock only covers the irq processing tables) */
static pthread_mutex_t bitters_gpio_ctrls_lock = PTHREAD_MUTEX_INITIALIZER;
#define BITTERS_GPIO_CTRLS_LOCK()				\
    pthread_mutex_lock(&bitters_gpio_ctrls_lock)
#define BITTERS_GPIO_CTRLS_UNLOCK()				\
    pthread_mutex_unlock(&bitters_gpio_ctrls_lock)

/* Serializes per-pin state transitions: pin->ctrl and pin->fd form a
 * test-and-set pair that enable/disable must apply atomically.
 * Lock order is  pins -> ctrls -> irq,  and the pins lock is never held
 * across controller teardown, which joins the irq processing thread --
 * a thread that may be inside a callback calling back into this API */
static pthread_mutex_t bitters_gpio_pins_lock = PTHREAD_MUTEX_INITIALIZER;
#define BITTERS_GPIO_PINS_LOCK()				\
    pthread_mutex_lock(&bitters_gpio_pins_lock)
#define BITTERS_GPIO_PINS_UNLOCK()				\
    pthread_mutex_unlock(&bitters_gpio_pins_lock)
#else
#define BITTERS_GPIO_CTRLS_LOCK()
#define BITTERS_GPIO_CTRLS_UNLOCK()
#define BITTERS_GPIO_PINS_LOCK()
#define BITTERS_GPIO_PINS_UNLOCK()
#endif




/*== Internal functions ================================================*/

#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
/* Set inside every interrupt processing thread. Such a thread must never
 * join another one: the target may be tearing down *our* controller from
 * its own callback, and the two would join each other for ever */
static __thread int bitters_gpio_in_irq_thread = 0;
#endif

#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
/* Installed solely so that BITTERS_SIGIRQ interrupts a blocking ppoll();
 * the signal carries no information of its own */
static void
_bitters_gpio_sigirq(int a) {
    (void)a;
}
#endif


static void
_bitters_gpio_ctrl_free(struct bitters_gpio_ctrl *ctrl)
{
#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
    pthread_cond_destroy(&ctrl->cb_done);
    pthread_mutex_destroy(&ctrl->irq_lock);
    free(ctrl->fds);
    free(ctrl->pfds);
    free(ctrl->pins);
#endif
    close(ctrl->fd);
    free(ctrl->name);
    free(ctrl);
}


static void
_bitters_gpio_ctrl_destroy(struct bitters_gpio_ctrl *ctrl)
{
    /* The controller has already been unlinked from the list by the
     * caller (under the list lock), so no other thread can reach it */

#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
    /* Snapshot the thread id first: once shutdown is set to self-release
     * the thread may free the controller at any moment, so ctrl must not
     * be touched afterwards */
    pthread_t thread   = ctrl->irq_thread;
    int       deferred = bitters_gpio_in_irq_thread;

    /* Request irq processing thread shutdown */
    pthread_mutex_lock(&ctrl->irq_lock);
    ctrl->shutdown = deferred ? 2 : 1;
    pthread_mutex_unlock(&ctrl->irq_lock);

    if (deferred) {
	/* Called from an irq callback. The thread cannot join itself,
	 * and joining a different irq thread is worse still: that one
	 * may be tearing down our own controller from its callback, so
	 * the two would join each other and neither controller would
	 * ever be released. Hand the teardown to the dying thread; it
	 * releases the controller on its way out.
	 * Signal before detaching -- while the thread is still joinable
	 * its id stays valid even if it has already exited. */
	pthread_kill(thread, BITTERS_SIGIRQ);
	pthread_detach(thread);
	return;
    }

    pthread_kill(thread, BITTERS_SIGIRQ);
    pthread_join(thread, NULL);
#endif

    _bitters_gpio_ctrl_free(ctrl);
}


/* Drop this pin's reference on its controller.
 * Returns the controller when this was the last reference -- already
 * unlinked from the list, so unreachable by other threads -- for the
 * caller to destroy once it holds no lock at all; NULL otherwise. */
static struct bitters_gpio_ctrl *
_bitters_gpio_ctrl_unref(struct bitters_gpio_ctrl *ctrl)
{
    int last;

    BITTERS_GPIO_CTRLS_LOCK();
    BITTERS_GPIO_ASSERT(ctrl->refcount > 0);
    ctrl->refcount--;
    last = (ctrl->refcount == 0);
    if (last) {
	/* Unlink while holding the lock, so no other thread can find
	 * and re-reference the controller */
	LIST_REMOVE(ctrl, entries);
    }
    BITTERS_GPIO_CTRLS_UNLOCK();

    return last ? ctrl : NULL;
}

static struct bitters_gpio_ctrl *
_bitters_gpio_pin_release_ctrl(bitters_gpio_pin_t *pin)
{
    struct bitters_gpio_ctrl *ctrl = pin->ctrl;
    pin->ctrl = NULL;
    return _bitters_gpio_ctrl_unref(ctrl);
}

#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
/* Take one more reference on a controller the caller already reaches
 * through a pin it holds the pins lock for, so the controller outlives
 * the release of that lock */
static void
_bitters_gpio_ctrl_ref(struct bitters_gpio_ctrl *ctrl)
{
    BITTERS_GPIO_CTRLS_LOCK();
    ctrl->refcount++;
    BITTERS_GPIO_CTRLS_UNLOCK();
}

/* Wait until a callback already running for pin has returned. The pin
 * must have been taken out of the dispatch table first, so that no new
 * one starts; a callback started later, after a re-registration, is
 * not waited for (cb_seq tells them apart).
 * Must be called with the pins lock released, since the callback may
 * take it, and not from an interrupt thread: a callback disabling its
 * own pin would wait for itself, and two threads could wait for each
 * other's callbacks. */
static void
_bitters_gpio_irq_quiesce(struct bitters_gpio_ctrl *ctrl,
			  bitters_gpio_pin_t *pin)
{
    if (bitters_gpio_in_irq_thread)
	return;
    pthread_mutex_lock(&ctrl->irq_lock);
    unsigned long seq = ctrl->cb_seq;
    while ((ctrl->cb_running == pin) && (ctrl->cb_seq == seq))
	pthread_cond_wait(&ctrl->cb_done, &ctrl->irq_lock);
    pthread_mutex_unlock(&ctrl->irq_lock);
}
#endif


/* Destroy a controller handed back by _bitters_gpio_pin_release_ctrl().
 * Must be called with no bitters lock held: it joins the irq processing
 * thread, which may be inside a callback that calls into this API. */
static void
_bitters_gpio_ctrl_release(struct bitters_gpio_ctrl *ctrl)
{
    if (ctrl == NULL)
	return;
    BITTERS_GPIO_LOG("releasing controller %s", ctrl->name);
    _bitters_gpio_ctrl_destroy(ctrl);
}

#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
/* Name of the IRQ thread: -DBITTERS_GPIO_IRQ_THREAD_NAME='"name"' to
 * change it; an empty one means the default. Linux refuses a name over
 * 15 characters with ERANGE and keeps the inherited one. The "" in
 * front makes anything but a string literal a compile error */
#define BITTERS_GPIO_IRQ_THREAD_DEFAULT "bitters_irq"
#ifndef BITTERS_GPIO_IRQ_THREAD_NAME
#define BITTERS_GPIO_IRQ_THREAD_NAME BITTERS_GPIO_IRQ_THREAD_DEFAULT
#endif
_Static_assert(sizeof("" BITTERS_GPIO_IRQ_THREAD_NAME) <= 16,
	       "BITTERS_GPIO_IRQ_THREAD_NAME longer than 15 characters");

static void *
bitters_gpio_irq_processing(void *args) {
    struct bitters_gpio_ctrl *ctrl = args;
    bitters_gpio_in_irq_thread = 1;

    /* Named from inside, so the name is set before any callback runs
     * and a callback may still rename its thread; without a name of its
     * own the thread shows its creator's in ps and top */
    (void)pthread_setname_np(pthread_self(),
			     sizeof("" BITTERS_GPIO_IRQ_THREAD_NAME) > 1
			     ? "" BITTERS_GPIO_IRQ_THREAD_NAME
			     : BITTERS_GPIO_IRQ_THREAD_DEFAULT);

    sigset_t mask;
    sigfillset(&mask);
    sigdelset(&mask, BITTERS_SIGIRQ);

    /* Deliver BITTERS_SIGIRQ only inside ppoll(), so a registration
     * change always interrupts the poll or is seen at its next entry */
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, BITTERS_SIGIRQ);
    pthread_sigmask(SIG_BLOCK, &blocked, NULL);

    int shutdown = 0;
    while (1) {
	/* Check for shutdown request (controller release) */
	/* Snapshot the descriptor table under the lock: ppoll() must not
	 * read ctrl->fds while a registration or a pin disable rewrites
	 * it, and revents then belongs to this thread alone */
	pthread_mutex_lock(&ctrl->irq_lock);
	shutdown = ctrl->shutdown;
	memcpy(ctrl->pfds, ctrl->fds, ctrl->lines * sizeof(struct pollfd));
	pthread_mutex_unlock(&ctrl->irq_lock);
	if (shutdown)
	    break;

	int rc = ppoll(ctrl->pfds, ctrl->lines, NULL, &mask);
	/* Check if we got interrupted to perform a reload of the
	 * file descriptors table
	 */
	if (rc < 0) {
	    if (errno == EINTR)
		continue;
	    /* Any other failure (EBADF after a line was closed under
	     * us, ENOMEM, ...) must not end this thread: it is the only
	     * one delivering interrupts, and the process would be left
	     * deaf. Log it and pause, so a persistent failure does not
	     * spin, then retry. */
	    BITTERS_GPIO_LOG("interrupt poll failed (%s)", strerror(errno));
	    struct timespec pause = { .tv_sec = 0, .tv_nsec = 100000000 };
	    nanosleep(&pause, NULL);
	    continue;
	}
	/* Find and process pin irq
	 */
	pthread_mutex_lock(&ctrl->irq_lock);
	for (int i = 0 ; i < ctrl->lines ; i++) {
	    if (! ctrl->pfds[i].revents)
		continue;
	    bitters_gpio_pin_t *pin = ctrl->pins[i];
	    /* Pin released while an event was pending */
	    if (pin == NULL)
		continue;
	    bitters_gpio_irq_cb_t cb      = pin->irq_cb;
	    void                 *cb_args = pin->irq_cb_args;
	    /* Service a pin only while its registration is still the one
	     * we polled. Another thread -- or a callback run earlier in
	     * this very scan -- may have unregistered it (which puts the
	     * line back in blocking mode) or re-enabled it onto a
	     * different descriptor. Reading in either case would consume
	     * an event nobody asked for, or block on an empty line while
	     * holding irq_lock. Skipping leaves the event in the kernel
	     * fifo for whoever polls it next, so nothing is lost.
	     * Re-validating per entry rather than abandoning the scan is
	     * what keeps a busy low-numbered line from starving the
	     * others. */
	    if ((cb == NULL)                     ||
		(ctrl->fds[i].fd  != pin->fd)    ||
		(ctrl->pfds[i].fd != pin->fd))
		continue;
	    // Consume event
	    BITTERS_GPIO_LOG("got interrupt on pin %d", pin->id);
	    if (bitters_gpio_irq_wait(pin) < 0)
		continue;
	    /* Don't hold the lock during the callback: it may
	     * legitimately re-register or disable the pin */
	    ctrl->cb_running = pin;
	    ctrl->cb_seq++;
	    pthread_mutex_unlock(&ctrl->irq_lock);
	    cb(pin, cb_args);
	    pthread_mutex_lock(&ctrl->irq_lock);
	    ctrl->cb_running = NULL;
	    pthread_cond_broadcast(&ctrl->cb_done);
	}
	pthread_mutex_unlock(&ctrl->irq_lock);
    };

    /* Shutdown was requested from one of our own callbacks: the
     * thread is detached and must release the controller itself */
    if (shutdown == 2)
	_bitters_gpio_ctrl_free(ctrl);

    return NULL;
}
#endif

/* The device (gpiochipN) whose chip label is the given one -- the label
 * being what the driver calls the chip, as GPIO_GET_CHIPINFO_IOCTL reports
 * it. Where several chips carry it the lowest-numbered wins, so the
 * answer does not depend on directory order.
 *
 * Returns 0 with devname filled in, -ENOENT when no chip carries the
 * label, or -errno from the scan itself.
 */
static int
_bitters_gpio_ctrl_resolve_label(const char *label, size_t len,
				 char *devname, size_t size)
{
    DIR           *dir;
    struct dirent *ent;
    unsigned long  best = ULONG_MAX;

    dir = opendir("/dev");
    if (dir == NULL)
	return -errno;

    while ((ent = readdir(dir)) != NULL) {
	char *end;
	if (strncmp(ent->d_name, "gpiochip", 8) != 0)
	    continue;
	unsigned long num = strtoul(ent->d_name + 8, &end, 10);
	if ((end == ent->d_name + 8) || (*end != '\0') || (num >= best))
	    continue;

	char path[sizeof("/dev/") + sizeof(ent->d_name)];
	snprintf(path, sizeof(path), "/dev/%s", ent->d_name);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
	    continue;
	struct gpiochip_info info;
	int rc = ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &info);
	close(fd);
	if ((rc == 0) &&
	    (strnlen(info.label, sizeof(info.label)) == len) &&
	    (strncmp(info.label, label, len) == 0))
	    best = num;
    }
    closedir(dir);

    if (best == ULONG_MAX)
	return -ENOENT;
    if (snprintf(devname, size, "gpiochip%lu", best) >= (int)size)
	return -ENAMETOOLONG;
    return 0;
}


/* Resolve a controller name, as a pin gives it, to a device name.
 *
 * Each alternative -- the name, or the parts of it separated by '|',
 * taken in order -- is first an entry under /dev, and if there is none
 * of that name, a chip label. The first that names something wins.
 * Device numbers are assigned at probe and are not the same on every
 * board or kernel; a label names the silicon, and a list of them names
 * a family of boards. An empty alternative is skipped.
 *
 * Returns 0 with devname filled in, or the failure of the last
 * alternative tried: -ENOENT when it named nothing.
 */
static int
_bitters_gpio_ctrl_resolve(const char *spec, char *devname, size_t size)
{
    int rc = -ENOENT;

    for (const char *alt = spec ; alt != NULL ; ) {
	const char *sep  = strchr(alt, BITTERS_GPIO_CTRL_ALT);
	const char *next = sep ? sep + 1 : NULL;
	size_t      len  = sep ? (size_t)(sep - alt) : strlen(alt);

	if (len == 0) {
	    alt = next;
	    continue;
	}

	// A device under /dev
	if (len < size) {
	    char        path[sizeof("/dev/") + BITTERS_GPIO_DEVNAME_SIZE];
	    struct stat st;
	    snprintf(path, sizeof(path), "/dev/%.*s", (int)len, alt);
	    if (stat(path, &st) == 0) {
		memcpy(devname, alt, len);
		devname[len] = '\0';
		return 0;
	    }
	}

	// A chip label
	rc = _bitters_gpio_ctrl_resolve_label(alt, len, devname, size);
	if (rc == 0)
	    return 0;

	alt = next;
    }

    return rc;
}


static struct bitters_gpio_ctrl *
_bitters_gpio_ctrl_create(const char *devname)
{
    int                       rc      = -EINVAL;
    int                       fd      = -1;
    int                       errno_saved;
    char                     *name    = NULL;
    char                     *devpath = NULL;
    struct bitters_gpio_ctrl *ctrl    = NULL;

    /* Create a new controller
     */
    // Allocate memory
    ctrl = calloc(1, sizeof(struct bitters_gpio_ctrl));
    if (ctrl == NULL) {
	BITTERS_GPIO_LOG("failed to allocate memory for gpio controller");
	goto failed;
    }

    // Duplicate chip name to avoid dangling pointer
    // if pin is later removed
    name = strdup(devname);
    if (name == NULL) {
	BITTERS_GPIO_LOG("failed to allocate memory for gpio name");
	goto failed;
    }

    // Build device path
    rc = asprintf(&devpath, "/dev/%s", devname);
    if (rc < 0) {
	errno = ENOMEM;
	BITTERS_GPIO_LOG("unable to build path to device name"
			 " (out of memory)");
	goto failed;
    }

    // Open device
    fd = open(devpath, O_RDONLY);
    if (fd < 0) {
	BITTERS_GPIO_LOG("failed to open %s (%s)", devpath, strerror(errno));
	goto failed;
    }
    BITTERS_GPIO_LOG("controller device %s opened (fd=%d)", devpath, fd);

#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
    // Get information about chip
    struct gpiochip_info cinfo;
    rc = ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &cinfo);
    if (rc < 0) {
	BITTERS_GPIO_LOG("failed to get information about %s (%s)",
			 devname, strerror(errno));
	goto failed;
    }
    ctrl->lines = cinfo.lines;
    ctrl->fds   = calloc(cinfo.lines, sizeof(struct pollfd));
    ctrl->pfds  = calloc(cinfo.lines, sizeof(struct pollfd));
    ctrl->pins  = calloc(cinfo.lines, sizeof(bitters_gpio_pin_t *));
    if ((ctrl->fds == NULL) || (ctrl->pfds == NULL) || (ctrl->pins == NULL)) {
	BITTERS_GPIO_LOG("failed to allocate memory for interrupt polling");
	goto failed;
    }
    for (int i = 0 ; i < ctrl->lines ; i++) {
	ctrl->fds[i].fd = -1;
    }
    BITTERS_GPIO_LOG("found %u lines for %s (%s)",
		     cinfo.lines, cinfo.name, cinfo.label);

    // Initialize lock protecting the irq processing tables
    rc = pthread_mutex_init(&ctrl->irq_lock, NULL);
    if (rc != 0) {
	/* pthread_* return a positive error number, and don't set errno */
	errno = rc;
	BITTERS_GPIO_LOG("failed to create irq table lock");
	goto failed;
    }
    rc = pthread_cond_init(&ctrl->cb_done, NULL);
    if (rc != 0) {
	errno = rc;
	BITTERS_GPIO_LOG("failed to create irq callback condition");
	pthread_mutex_destroy(&ctrl->irq_lock);
	goto failed;
    }

    // Create IRQ processing thread
    rc = pthread_create(&ctrl->irq_thread, NULL,
			bitters_gpio_irq_processing, ctrl);
    if (rc != 0) {
	/* pthread_* return a positive error number, and don't set errno */
	errno = rc;
	BITTERS_GPIO_LOG("failed to create irq processing thread");
	pthread_cond_destroy(&ctrl->cb_done);
	pthread_mutex_destroy(&ctrl->irq_lock);
	goto failed;
    }
#endif

    // Release memory
    free(devpath);

    // Initialise
    ctrl->fd   = fd;
    ctrl->name = name;
    return ctrl;

    // Deal with failures
    //   The caller reports the failure as -errno, and neither close()
    //   nor free() is required to leave errno untouched, so the cause is
    //   saved across the cleanup
 failed:
    errno_saved = errno;
    if (fd >= 0)
	close(fd);
    free(devpath);
    free(name);
#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
    if (ctrl != NULL) {
	free(ctrl->fds);
	free(ctrl->pfds);
	free(ctrl->pins);
    }
#endif
    free(ctrl);
    errno = errno_saved;
    return NULL;
}


static int
_bitters_gpio_pin_associate_ctrl(bitters_gpio_pin_t *pin)
{
    int                       rc      = -EINVAL;
    struct bitters_gpio_ctrl *ctrl    = NULL;
    char                      devname[BITTERS_GPIO_DEVNAME_SIZE];

    /* Resolve the controller name to a device
     *  (outside the lock: it may scan /dev, and needs nothing shared)
     */
    rc = _bitters_gpio_ctrl_resolve(pin->ctrl_devname,
				    devname, sizeof(devname));
    if (rc < 0) {
	BITTERS_GPIO_LOG("no gpio controller matches %s (%s)",
			 pin->ctrl_devname, strerror(-rc));
	return rc;
    }

    BITTERS_GPIO_CTRLS_LOCK();

    /* Lookup for existing controller
     *  (by the device it resolved to, so a label and the device name it
     *   stands for share one controller)
     */
    for (ctrl =  LIST_FIRST(&bitters_gpio_ctrls) ; ctrl ; ctrl = LIST_NEXT(ctrl, entries)) {
	if (! strcmp(ctrl->name, devname)) {
	    BITTERS_GPIO_LOG("found instanciated gpio controller (%s)",
			     ctrl->name);
	    goto associate;
	}
    }

    /* Create a new controller
     */
    ctrl = _bitters_gpio_ctrl_create(devname);
    if (ctrl == NULL) {
	rc = -errno;
	goto failed;
    }

    // Attach to controler list
    LIST_INSERT_HEAD(&bitters_gpio_ctrls, ctrl, entries);

    // Associate
 associate:
#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
    BITTERS_GPIO_ASSERT(pin->id < ctrl->lines);
#endif
    ctrl->refcount++;
    pin->ctrl = ctrl;
    BITTERS_GPIO_LOG("controller %s associated to pin %d", ctrl->name, pin->id);
    BITTERS_GPIO_CTRLS_UNLOCK();
    return 0;

    // Deal with failures
 failed:
    BITTERS_GPIO_CTRLS_UNLOCK();
    return rc;
}



static inline int
_bitters_gpio_pin_ensure_associated(bitters_gpio_pin_t *pin)
{
    if (pin->ctrl != NULL)
	return 0;
    return _bitters_gpio_pin_associate_ctrl(pin);
}



#if !defined(BITTERS_SILENCE_WARNING    ) &&				\
    !defined(BITTERS_SILENCE_RPI_WARNING)
static void
_bitters_gpio_warn_about_hardware_config(void) {
    static int once = 0;
    if (__atomic_exchange_n(&once, 1, __ATOMIC_RELAXED) ||
	(getenv("BITTERS_SILENCE_WARNING"    ) != NULL) ||
	(getenv("BITTERS_SILENCE_RPI_WARNING") != NULL)) return;

    fprintf(stderr,
	"\n"
	"bitters: a pin enabled with BITTERS_GPIO_BIAS_DEFAULT keeps the\n"
	"       | pull-up / pull-down / no-pull configured at boot, with\n"
	"       |   * pinctrl     (see: pinctrl help)\n"
	"       |   * config.txt  (see: config-txt/gpio.md)\n"
	"       |   * device-tree with brcm,pull (see: brcm,bcm2835-gpio.txt)\n"
	"\n");
}

#  define BITTERS_GPIO_WARN_ABOUT_HARDWARE_CONFIG()			\
    _bitters_gpio_warn_about_hardware_config()
#else
#  define BITTERS_GPIO_WARN_ABOUT_HARDWARE_CONFIG()	((void)0)
#endif



/*== Exported functions ================================================*/

int
bitters_gpio_init(void)
{
#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
    /* Install dummy signal handler (to have interrupted system call) */
    struct sigaction sigact = { .sa_handler = _bitters_gpio_sigirq };
    struct sigaction oldsigact;
    int rc = sigaction(BITTERS_SIGIRQ, &sigact, &oldsigact);
    if (rc < 0) {
	BITTERS_LOG("failed to install signal hander for %s",
		    strsignal(BITTERS_SIGIRQ));
	return -errno;
    }
    /* Our own handler, left by an earlier init: already initialized.
     * Without this, a second bitters_gpio_init() -- directly, or after
     * bitters_init() -- mistakes our own handler for a third-party one
     * and trips the assert below */
    if (oldsigact.sa_handler == _bitters_gpio_sigirq)
	goto initialized;
    /* Assert to fail hard in debug builds; NDEBUG builds fall through
     * to the graceful recovery below */
    BITTERS_ASSERT((oldsigact.sa_handler   == NULL) &&
		   (oldsigact.sa_sigaction == NULL));
    if ((oldsigact.sa_handler   != NULL) ||
	(oldsigact.sa_sigaction != NULL)) {
	// Restore original signal handler
	sigaction(BITTERS_SIGIRQ, &oldsigact, NULL);
	// Warn about it
	char *signame = strsignal(BITTERS_SIGIRQ);
	fprintf(stderr,
	"\n"
	"bitters: process is already intercepting %s\n"
	"       | orignal handler has been restored\n"
	"       | you can either:\n"
	"       |   * compile defining BITTERS_SIGIRQ to another signal\n"
	"       |   * change your program so that %s is free to be used\n"
	"       |   * don't use bitters IRQ callback\n"
	"\n", signame, signame);
	return -EBUSY;
    }
 initialized:
#endif

    return 0;
}



int
bitters_gpio_pin_enable(bitters_gpio_pin_t *pin, bitters_gpio_cfg_t *cfg)
{
    int rc;
    struct bitters_gpio_ctrl *dying = NULL;

    BITTERS_GPIO_ASSERT_PIN(pin);

    /* pin->ctrl and pin->fd are read and written as one transition */
    BITTERS_GPIO_PINS_LOCK();

    int associated_here = (pin->ctrl == NULL);
    rc = _bitters_gpio_pin_ensure_associated(pin);
    if (rc < 0) {
	BITTERS_GPIO_PINS_UNLOCK();
	return rc;
    }

    // Already enabled ?
    if (pin->fd >= 0) {
	BITTERS_GPIO_PINS_UNLOCK();
	return 0;
    }

    // Build flags
    uint64_t flags = 0;
    switch(cfg->dir) {
    case BITTERS_GPIO_DIR_INPUT:
	flags |= GPIO_V2_LINE_FLAG_INPUT;
	switch(cfg->interrupt) {
	case BITTERS_GPIO_INTERRUPT_DISABLED:
	    break;
	case BITTERS_GPIO_INTERRUPT_RISING_EDGE:
	    flags |= GPIO_V2_LINE_FLAG_EDGE_RISING;
	    break;
	case BITTERS_GPIO_INTERRUPT_FALLING_EDGE:
	    flags |= GPIO_V2_LINE_FLAG_EDGE_FALLING;
	    break;
	case BITTERS_GPIO_INTERRUPT_BOTH_EDGE:
	    flags |= GPIO_V2_LINE_FLAG_EDGE_RISING  |
		GPIO_V2_LINE_FLAG_EDGE_FALLING ;
	    break;
	default:
	    BITTERS_GPIO_LOG("unexepected interrupt value");
	    rc = -EINVAL;
	    goto failed;
	}
	break;

    case BITTERS_GPIO_DIR_OUTPUT:
	flags |= GPIO_V2_LINE_FLAG_OUTPUT;
	switch(cfg->mode) {
	case BITTERS_GPIO_MODE_OPEN_DRAIN:
	    flags |= GPIO_V2_LINE_FLAG_OPEN_DRAIN;
	    break;
	case BITTERS_GPIO_MODE_OPEN_SOURCE:
	    flags |= GPIO_V2_LINE_FLAG_OPEN_SOURCE;
	    break;
	case BITTERS_GPIO_MODE_DEFAULT:
	    break;
	default:
	    BITTERS_GPIO_LOG("unexepected mode value");
	    rc = -EINVAL;
	    goto failed;
	}
	break;

    default:
	BITTERS_GPIO_LOG("unexepected direction value");
	rc = -EINVAL;
	goto failed;
    }

    // Bias, for either direction: a released open-drain or open-source
    // line is not driven, so its pull decides the level it rests at.
    // Leaving the pull to the boot configuration matters only where
    // the line can float, so a push-pull output is not warned about.
    switch(cfg->bias) {
    case BITTERS_GPIO_BIAS_DISABLED:
	flags |= GPIO_V2_LINE_FLAG_BIAS_DISABLED;
	break;
    case BITTERS_GPIO_BIAS_PULL_UP:
	flags |= GPIO_V2_LINE_FLAG_BIAS_PULL_UP;
	break;
    case BITTERS_GPIO_BIAS_PULL_DOWN:
	flags |= GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN;
	break;
    case BITTERS_GPIO_BIAS_DEFAULT:
	if ((cfg->dir  == BITTERS_GPIO_DIR_INPUT   ) ||
	    (cfg->mode != BITTERS_GPIO_MODE_DEFAULT))
	    BITTERS_GPIO_WARN_ABOUT_HARDWARE_CONFIG();
	break;
    default:
	BITTERS_GPIO_LOG("unexepected bias value");
	rc = -EINVAL;
	goto failed;
    }

    if ((cfg->interrupt != BITTERS_GPIO_INTERRUPT_DISABLED) &&
	(cfg->dir       != BITTERS_GPIO_DIR_INPUT         )) {
	BITTERS_GPIO_LOG("when using interrupt direction must be input");
	rc = -EINVAL;
	goto failed;
    }

    // Active low, for either direction: the kernel then inverts the
    // line, so values, default value and edges are all logical
    if (cfg->active_low)
	flags |= GPIO_V2_LINE_FLAG_ACTIVE_LOW;

    // Create gpio line request
    //  (unused config.attrs slots must stay zeroed:
    //   recent kernels reject requests with data beyond num_attrs)
    struct gpio_v2_line_request req = {
	.num_lines        = 1,
	.offsets          = { [0] = pin->id },
	.config.flags     = flags,
    };
    unsigned int n = 0;
    if (cfg->dir == BITTERS_GPIO_DIR_OUTPUT) {
	req.config.attrs[n].mask        = 1 << 0;
	req.config.attrs[n].attr.id     = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
	req.config.attrs[n].attr.values = (cfg->defval ? 1 : 0) << 0;
	n++;
    }
    if ((cfg->dir == BITTERS_GPIO_DIR_INPUT) && (cfg->debounce > 0)) {
	req.config.attrs[n].mask                    = 1 << 0;
	req.config.attrs[n].attr.id                 = GPIO_V2_LINE_ATTR_ID_DEBOUNCE;
	req.config.attrs[n].attr.debounce_period_us = cfg->debounce;
	n++;
    }
    req.config.num_attrs = n;

    /* Label is optional; req is zero-initialized, so copying at most
     * sizeof-1 bytes keeps the consumer string NUL-terminated */
    if (cfg->label != NULL)
	strncpy(req.consumer, cfg->label, sizeof(req.consumer) - 1);

    // Call ioctl
    rc = ioctl(pin->ctrl->fd, GPIO_V2_GET_LINE_IOCTL, &req);
    if (rc < 0) {
	BITTERS_GPIO_LOG("failed to issue GPIO_V2_GET_LINE IOCTL"
			 " for pin %d (%s)", pin->id, strerror(errno));
	rc = -errno;
	goto failed;
    }

    // Store file descriptor
    //  (can be useful: req.event_buffer_size)
    pin->fd = req.fd;

    // Set interrupt handling status
    if (cfg->interrupt != BITTERS_GPIO_INTERRUPT_DISABLED) {
	pin->flags |= GPIO_PIN_FLAG_INTERRUPT;
    }

    // Job's done
    BITTERS_GPIO_LOG("pin %d (%s) enabled (fd=%d)",
		     pin->id, cfg->label, pin->fd);
    BITTERS_GPIO_PINS_UNLOCK();
    return 0;

    // Deal with failures
    //   Withdraw the controller association acquired at entry: with
    //   pin->fd left at -1, disable() would return early and the
    //   controller reference (device fd, irq thread) could otherwise
    //   never be released
 failed:
    if (associated_here)
	dying = _bitters_gpio_pin_release_ctrl(pin);
    BITTERS_GPIO_PINS_UNLOCK();
    _bitters_gpio_ctrl_release(dying);
    return rc;
}



int
bitters_gpio_pin_disable(bitters_gpio_pin_t *pin)
{
    struct bitters_gpio_ctrl *dying = NULL;

    BITTERS_GPIO_ASSERT_PIN(pin);

    BITTERS_GPIO_PINS_LOCK();

    // Already disabled (or never enabled) ?
    if (pin->fd < 0) {
	BITTERS_GPIO_PINS_UNLOCK();
	return 0;
    }

#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
    /* Remove pin from irq callback processing before closing its
     * descriptor, otherwise the processing thread would keep polling
     * a stale descriptor (POLLNVAL) and spin invoking the callback */
    /* Not conditioned on pin->irq_cb: bitters_gpio_irq_callback(pin, NULL)
     * clears the callback but leaves the pin registered in the controller
     * table, so testing irq_cb here would leave a pointer to the -- now
     * released, possibly freed -- pin behind */
    if (pin->ctrl != NULL) {
	int registered;
	pthread_mutex_lock(&pin->ctrl->irq_lock);
	registered       = (pin->ctrl->pins[pin->id] != NULL);
	pin->irq_cb      = NULL;
	pin->irq_cb_args = NULL;
	pin->ctrl->fds[pin->id].fd = -1;
	pin->ctrl->pins[pin->id]   = NULL;
	pthread_mutex_unlock(&pin->ctrl->irq_lock);
	/* Notify irq processing thread of changes */
	if (registered)
	    pthread_kill(pin->ctrl->irq_thread, BITTERS_SIGIRQ);
    }
#endif

    // Disable pin, by closing file descriptor
    /* On Linux the descriptor is released even when close() fails
     * (e.g. EINTR), so the pin is marked disabled and the controller
     * released regardless: keeping the stale fd would turn a retry
     * into a double close of a possibly reused descriptor */
    int rc = close(pin->fd);
    if (rc < 0) {
	rc = -errno;
	BITTERS_GPIO_LOG("failed to disable pin %s[%d] (%s)",
		 pin->ctrl_devname, pin->id, strerror(errno));
    }

    // Mark as disabled
    pin->flags = 0;
    pin->fd    = -1;

    // Detach from the controller, but keep its reference until a
    // callback still running for this pin has returned: the caller may
    // free the pin as soon as this call returns
    struct bitters_gpio_ctrl *ctrl = pin->ctrl;
    pin->ctrl = NULL;

    BITTERS_GPIO_PINS_UNLOCK();

    if (ctrl != NULL) {
#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
	_bitters_gpio_irq_quiesce(ctrl, pin);
#endif
	// Release the controller reference (the controller itself is
	// destroyed when its last pin is released)
	dying = _bitters_gpio_ctrl_unref(ctrl);
    }

    /* Teardown happens with no lock held: it joins the irq thread */
    _bitters_gpio_ctrl_release(dying);

    // Job's done (rc reports a close() failure, the pin is disabled)
    return rc;
}



int
bitters_gpio_pin_read(bitters_gpio_pin_t *pin, int *val)
{
    BITTERS_GPIO_ASSERT_PIN(pin);
    BITTERS_GPIO_ASSERT_PIN_ASSOCIATED(pin);

    struct gpio_v2_line_values values = { .mask = 1 << 0 };
    int rc = ioctl(pin->fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &values);
    if (rc < 0) {
	rc = -errno;
	BITTERS_GPIO_LOG("failed to issue GPIOHANDLE_GET_LINE_VALUES"
			 " on pin %d (%s)", pin->id, strerror(errno));
	return rc;
    }

    if (val != NULL)
	*val = (values.bits & (1 << 0)) ? 1 : 0;

    return 0;
}



int
bitters_gpio_pin_write(bitters_gpio_pin_t *pin, int val)
{
    BITTERS_GPIO_ASSERT_PIN(pin);
    BITTERS_GPIO_ASSERT_PIN_ASSOCIATED(pin);

    struct gpio_v2_line_values values = {
	.mask = 1                    << 0,
	.bits = ((val == 0) ? 0 : 1) << 0
    };

    int rc = ioctl(pin->fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &values);
    if (rc < 0) {
	rc = -errno;
	BITTERS_GPIO_LOG("failed to issue GPIO_V2_LINE_SET_VALUES"
			 " on pin %d (%s)", pin->id, strerror(errno));
	return rc;
    }

    return 0;
}



int
bitters_gpio_irq_wait(bitters_gpio_pin_t *pin) {
    BITTERS_GPIO_ASSERT_PIN(pin);
    BITTERS_GPIO_ENSURE_INTERRUPT_PIN(pin);

    // [GPIO_V2_LINES_MAX * 16]
    struct gpio_v2_line_event event = { 0 };
    ssize_t size = read(pin->fd, &event, sizeof(event));

    if (size < 0) {
	BITTERS_GPIO_LOG("failed to read event (%s)", strerror(errno));
	return -errno;
    } else if (size != sizeof(event)) {
	BITTERS_GPIO_LOG("got event of unexpected size");
	return -ERANGE;
    }

    return event.id;
}



int
bitters_gpio_irq_fill_pollfd(bitters_gpio_pin_t *pin, struct pollfd *pfd)
{
    BITTERS_GPIO_ASSERT_PIN(pin);
    BITTERS_GPIO_ENSURE_INTERRUPT_PIN(pin);

    pfd->fd     = pin->fd;
    pfd->events = BITTERS_GPIO_POLL_EVENTS;

    return 0;
}



int
bitters_gpio_irq_callback(bitters_gpio_pin_t *pin,
			  bitters_gpio_irq_cb_t cb, void *args)
{
    BITTERS_GPIO_ASSERT_PIN(pin);
    BITTERS_GPIO_ENSURE_INTERRUPT_PIN(pin);

#if defined(BITTERS_WITH_GPIO_IRQ) && defined(BITTERS_WITH_THREADS)
    BITTERS_GPIO_PINS_LOCK();

    /* Re-check under the lock: the interrupt flag was tested on entry
     * without it, so the pin may have been disabled and re-enabled with
     * a different configuration in between */
    if ((! (pin->flags & GPIO_PIN_FLAG_INTERRUPT)) || (pin->ctrl == NULL)) {
	BITTERS_GPIO_PINS_UNLOCK();
	return -EINVAL;
    }

    /* The dispatch loop reads the line while holding irq_lock, so that
     * read must never block: a descriptor that polls ready without
     * readable data would otherwise pin the lock -- and with it every
     * pin operation -- for as long as no edge arrives. A pin driven by
     * bitters_gpio_irq_wait() keeps blocking semantics, as documented. */
    int fl = fcntl(pin->fd, F_GETFL, 0);
    if ((fl < 0) ||
	(fcntl(pin->fd, F_SETFL, (cb != NULL) ? (fl |  O_NONBLOCK)
					      : (fl & ~O_NONBLOCK)) < 0)) {
	/* Registering a callback on a descriptor left blocking would put
	 * the very hang above back in place, so refuse rather than
	 * degrade. Unregistering only restores blocking mode: failing
	 * that is harmless, and refusing would be worse -- it would
	 * leave the callback installed */
	if (cb != NULL) {
	    int err = -errno;
	    BITTERS_GPIO_LOG("failed to set pin %d non-blocking (%s)",
			     pin->id, strerror(errno));
	    BITTERS_GPIO_PINS_UNLOCK();
	    return err;
	}
	BITTERS_GPIO_LOG("failed to restore blocking mode on pin %d (%s)",
			 pin->id, strerror(errno));
    }

    pthread_mutex_lock(&pin->ctrl->irq_lock);

    /* Save callback information */
    pin->irq_cb      = cb;
    pin->irq_cb_args = args;

    /* Initialize polling structure (if callback is null disable) */
    struct pollfd *pfd = &pin->ctrl->fds[pin->id];
    pfd->fd     = (cb != NULL) ? pin->fd : -1;
    pfd->events = BITTERS_GPIO_POLL_EVENTS;

    /* Save pin in controller table */
    pin->ctrl->pins[pin->id] = pin;

    pthread_mutex_unlock(&pin->ctrl->irq_lock);

    /* Notify irq processing thread of changes */
    struct bitters_gpio_ctrl *ctrl = pin->ctrl;
    int rc = pthread_kill(ctrl->irq_thread, BITTERS_SIGIRQ);

    /* Unregistering returns only once a callback already running for
     * this pin has finished: the caller goes on to tear down what the
     * callback uses. The extra reference keeps the controller alive
     * while the pins lock is released, which the wait needs since the
     * callback may itself take that lock */
    if (cb == NULL) {
	_bitters_gpio_ctrl_ref(ctrl);
	BITTERS_GPIO_PINS_UNLOCK();
	_bitters_gpio_irq_quiesce(ctrl, pin);
	_bitters_gpio_ctrl_release(_bitters_gpio_ctrl_unref(ctrl));
    } else {
	BITTERS_GPIO_PINS_UNLOCK();
    }

    if (rc != 0) {
	/* pthread_* return a positive error number, and don't set errno */
	return -rc;
    }

    /* Job's done */
    return 0;
#else
    /* Not supported */
    (void)cb; (void)args;
    return -ENOSYS;
#endif
}



/*
 * Local Variables:
 * c-basic-offset: 4
 * End:
 */
