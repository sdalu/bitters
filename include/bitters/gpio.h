/*
 * Copyright (c) 2019-2020,2024-2026
 * Stephane D'Alu, Inria Chroma / Inria Agora, INSA Lyon, CITI Lab.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __BITTERS__GPIO__H
#define __BITTERS__GPIO__H

/**
 * @file  gpio.c
 * @brief GPIO interface
 *
 * @addtogroup Bitters
 * @{
 */


/* Whether this build has the GPIO subsystem, and so whether this header
 * declares it.
 *
 * Passed when compiling bitters -- the Makefile has it in FEATURES -- and
 * carried to consumers of an installed library by bitters.pc. A vendored
 * tree names the subsystems it took, on its own files as well as on
 * bitters.c, and a bitters_gpio_pin_enable() call in a build that did not take gpio.c is then
 * a compile error in the file that made it: earlier than a missing symbol
 * at link time, and unmissable next to a runtime code a caller ignoring
 * return values would never see.
 *
 * Unlike BITTERS_WITH_THREADS this says nothing about how bitters itself
 * was built -- it says which sources the program carries, which is the
 * program's own choice. That is why it may gate a declaration where
 * BITTERS_WITH_THREADS must not (18fd153): a consumer cannot know how the
 * library was compiled, but it certainly knows what it compiled.
 */
#if defined(BITTERS_WITH_GPIO) || defined(__DOXYGEN__)

#include <stddef.h>
#include <stdint.h>
#include <poll.h>


/*== Constants =========================================================*/

/**
 * Input direction for GPIO pin
 */
#define BITTERS_GPIO_DIR_INPUT 				0
/**
 * Output direction for GPIO pin
 */
#define BITTERS_GPIO_DIR_OUTPUT				1


/**
 * Push-pull output (the kernel configures it when the line is requested)
 */
#define BITTERS_GPIO_MODE_DEFAULT			0
/**
 * Configure open drain behaviour for GPIO pin
 */
#define BITTERS_GPIO_MODE_OPEN_DRAIN			1
/**
 * Configure open source behaviour for GPIO pin
 */
#define BITTERS_GPIO_MODE_OPEN_SOURCE			2


/**
 * Keep the bias configured at boot
 * See: - pinctrl     (see: pinctrl help)
 *      - device-tree with brcm,pull (see: brcm,bcm2835-gpio.txt)
 *      - config.txt  (see: config-txt/gpio.md)
 */
#define BITTERS_GPIO_BIAS_DEFAULT			0
/**
 * Disable bias behaviour.
 */
#define BITTERS_GPIO_BIAS_DISABLED			1
/**
 * Configure pull-up behaviour for GPIO pin
 */
#define BITTERS_GPIO_BIAS_PULL_UP			2
/**
 * Configure pull-down behaviour for GPIO pin
 */
#define BITTERS_GPIO_BIAS_PULL_DOWN			3


/**
 * Disable interrupt processing
 */
#define BITTERS_GPIO_INTERRUPT_DISABLED			0x0
/**
 * Process interrupt on rising edge
 */
#define BITTERS_GPIO_INTERRUPT_RISING_EDGE		0x1
/**
 * Process interrupt on falling edge
 */
#define BITTERS_GPIO_INTERRUPT_FALLING_EDGE		0x2
/**
 * Process interrupt on rising and falling edge
 */
#define BITTERS_GPIO_INTERRUPT_BOTH_EDGE		0x3


/**
 * GPIO pin not used
 */
#define BITTERS_GPIO_PIN_NONE   			NULL


/**
 * Value to use when polling on gpio
 */
#define BITTERS_GPIO_POLL_EVENTS			(POLLPRI | POLLIN)


/*
 * Mark pin as enabled for interrupt processing
 */
#define GPIO_PIN_FLAG_INTERRUPT		0x01




/*== Macros ============================================================*/

/**
 * Initialize a GPIO pin
 * Ex: bitters_gpio_pin_t rst = BITTERS_GPIO_PIN_INITIALIZER(dev, pin);
 */
#define BITTERS_GPIO_PIN_INITIALIZER(_dev, _pin)			\
    {									\
       .id           = (_pin ),						\
       .ctrl_devname = (_dev),						\
       .ctrl         = NULL,						\
       .fd           = -1,						\
   }


/**
 * Initialize an already declared GPIO pin at runtime
 * (delegates to BITTERS_GPIO_PIN_INITIALIZER, so every other field
 *  -- flags, irq callback, ... -- is zeroed as well)
 * Ex: bitters_gpio_pin_t rst;
 *     BITTERS_GPIO_PIN_INIT(&rst, dev, pin);
 */
#define BITTERS_GPIO_PIN_INIT(_p, _dev, _pin)				\
    do {								\
	*(_p) = (bitters_gpio_pin_t)					\
	    BITTERS_GPIO_PIN_INITIALIZER(_dev, _pin);			\
    } while(0)


/**
 * Extract the file descriptor use for irq processing from the pin
 * @note Undefined behaviour if used with bitters_gpio_irq_callback
 *
 * @param _pin 		pin identification
 * @return -1           if pin not enabled for interrupt processing
 * @return		file descriptor
 *
 * ~~~
 * struct pollfd pfd = { .fd     = BITTERS_GPIO_IRQ_FD(pin),
 *                       .events = BITTERS_GPIO_POLL_EVENTS }
 * ~~~
 */
#define BITTERS_GPIO_IRQ_FD(_pin)					\
    (((_pin)->flags & GPIO_PIN_FLAG_INTERRUPT) ? (_pin)->fd : -1)




/*== Structures ========================================================*/

/* Forward declaration */
struct bitters_gpio_ctrl;
struct bitters_gpio_pin;

typedef void (*bitters_gpio_irq_cb_t)(struct bitters_gpio_pin *pin, void *args);


/**
 * GPIO pin configuration.
 *
 * With @c active_low set the line's active state is physical low, and
 * everything this API says about the pin is then logical: a value of 1
 * written, read or given as @c defval is the line driven or seen low,
 * and a rising edge is the line going low. The kernel does the
 * inversion. It is the way to say how a relay board or an open-collector
 * sensor is wired once, at enable, rather than at every read and write.
 */
typedef struct bitters_gpio_cfg {
    const char *label;	/**< IO: informative label for system information */
    uint8_t  dir;	/**< IO: gpio direction (input | output)  	  */
    uint8_t  mode;	/**<  O: gpio mode (open drain, open source, ...) */
    uint8_t  bias;	/**< I : gpio bias (pull-up, pull-down, ...)	  */
    uint8_t  interrupt;	/**< I : interrupt processing 			  */
    uint32_t debounce;  /**< I : debounce for input, 0 = none             */
    int      defval;	/**<  O: default value when enabling output 	  */
    uint8_t  active_low;/**< IO: 1 = active state is physical low	  */
} bitters_gpio_cfg_t;


/**
 * GPIO pin definition.
 *
 * The controller, @c ctrl_devname, is resolved to a device when the pin
 * is first enabled. It is one of, or several separated by @c '|' and
 * tried in order:
 *
 *  - a device name under @c /dev, such as @c "gpiochip0";
 *  - a chip label, such as @c "pinctrl-rp1": what the driver calls the
 *    chip, as @c gpiodetect prints it in brackets. The lowest-numbered
 *    chip carrying it is taken.
 *
 * Device numbers are assigned at probe and are not the same on every
 * board or kernel, where a label names the silicon; a list of labels
 * names a family of boards. @c BITTERS_RPI_GPIO_CHIP in
 * <bitters/rpi.h> is one. The first alternative that names something
 * wins; a label and the device name it stands for share one controller.
 * Enabling a pin whose controller names nothing fails with @c -ENOENT.
 */
typedef struct bitters_gpio_pin {
    int   id;				/**< pin id			*/
    const char *ctrl_devname;		/**< controller: device name,
					     chip label, or alternatives */
    /* private */
    uint8_t flags;			// Flags for configuration state
    struct bitters_gpio_ctrl *ctrl;	// Back pointer on controller
    int fd;				// File descriptor for pin
    /* Present in every configuration on purpose. These used to be
     * conditional on BITTERS_WITH_THREADS, which made the size and
     * layout of this caller-allocated structure depend on a compile
     * flag: a library and an application built with different settings
     * disagreed about it with no link error and no warning. The two
     * pointers cost less than that hazard. */
    bitters_gpio_irq_cb_t irq_cb;	// Callback for irq processing
    void *irq_cb_args;			// Data pointer for irq callback
} bitters_gpio_pin_t;


/**
 * Initialize the GPIO subsystem.
 *
 * Installs the signal handler the interrupt threads need, so unlike the
 * SPI and I2C ones this has real work to do. bitters_init() calls it, and
 * so may you if you use the GPIO API without the rest of the library;
 * calling both, in either order, is fine.
 *
 * @return < 0 in case of error (-errno)
 */
int bitters_gpio_init(void);

/**
 * Enable the pin according to the selected configuration.
 *
 * @note Thread-safe. Pin state transitions -- enable, disable and
 *       interrupt callback registration -- are serialized internally, so
 *       several threads may act on the same pin; the loser of a
 *       concurrent enable simply observes the pin as already enabled.
 *       Calling back into this API from an interrupt callback is
 *       supported, including releasing the last pin of a controller.
 *       The pin structure itself must not be re-initialized or freed
 *       while another thread is still using it.
 *
 * @param pin 		pin identification
 * @param cfg		pin configuration
 * @return < 0 in case of error (-errno)
 */
int bitters_gpio_pin_enable(bitters_gpio_pin_t *pin, bitters_gpio_cfg_t *cfg);

/**
 * Disable the pin.
 * @note Returns only once a callback already running for the pin has
 *       returned, so the pin may be freed afterwards. Called from an
 *       interrupt callback it does not wait.
 *
 * @param pin 		pin identification
 * @return < 0 in case of error (-errno)
 */

int bitters_gpio_pin_disable(bitters_gpio_pin_t *pin);
/**
 * Read pin value.
 *
 * @param pin 		pin identification
 * @param value		pin value (0=low, 1=high; inverted when the pin
 *			was enabled with @c active_low)
 * @return < 0 in case of error (-errno)
 */

int bitters_gpio_pin_read(bitters_gpio_pin_t *pin, int *value);

/**
 * Write value to the pin.
 *
 * @param pin 		pin identification
 * @param value		pin value (0=low, 1=high; inverted when the pin
 *			was enabled with @c active_low)
 * @return < 0 in case of error (-errno)
 */
int bitters_gpio_pin_write(bitters_gpio_pin_t *pin, int value);

/**
 * Wait for interrupt on pin.
 * @note Undefined behaviour if used with bitters_gpio_irq_callback
 *
 * @param pin 		pin identification
 * @return -EINVAL	if pin was not enabled for interrupt
 * @return < 0 in case of error (-errno)
 * @return the event id (@c GPIO_V2_LINE_EVENT_RISING_EDGE or
 *         @c GPIO_V2_LINE_EVENT_FALLING_EDGE) on success
 */
int bitters_gpio_irq_wait(bitters_gpio_pin_t *pin);

/**
 * Fill a pollfd structure, allowing to explicitly perform
 * a poll/ppoll request combining several file descriptors
 * @note Undefined behaviour if used with bitters_gpio_irq_callback
 *
 * @param pin 		pin identification
 * @param[out] pfd      pointer to a pollfd structure
 * @return -EINVAL	if pin was not enabled for interrupt
 */
int bitters_gpio_irq_fill_pollfd(bitters_gpio_pin_t *pin, struct pollfd *pfd);

/**
 * Register a callback for processing interrupt on pin.
 * @note Undefined behaviour if used with bitters_gpio_irq_wait or poll
 * @note Unregistering (cb NULL) returns only once a callback already
 *       running for the pin has returned, so what it uses may be torn
 *       down afterwards. Called from an interrupt callback it does not
 *       wait.
 * @note Always declared. A library built without BITTERS_WITH_GPIO_IRQ
 *       and BITTERS_WITH_THREADS returns @c -ENOSYS here instead of
 *       omitting the function, so this header does not depend on how
 *       the library was compiled.
 *
 * @param pin 		pin identification
 * @param cb		callback (use NULL to disable)
 * @param args		argument passed to the callback
 * @return -ENOSYS	if the library was built without interrupt
 *			callback support
 * @return < 0 in case of error (-errno)
 */
int bitters_gpio_irq_callback(bitters_gpio_pin_t *pin,
			      bitters_gpio_irq_cb_t cb, void *args);
#endif	/* BITTERS_WITH_GPIO */

/** @} */

#endif
