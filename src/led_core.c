/*
   +----------------------------------------------------------------------+
   | php-baremetal: ext-led                                               |
   +----------------------------------------------------------------------+
   | Copyright (c) 2026 Gianfrancesco Aurecchia                           |
   +----------------------------------------------------------------------+
   | This source file is subject to the MIT license, that is bundled with |
   | this package in the file LICENSE.                                    |
   +----------------------------------------------------------------------+
   | Authors: Gianfrancesco Aurecchia <gianfri@php-baremetal.com>         |
   +----------------------------------------------------------------------+
*/

/*
 * Baremetal\Led\Device -- the shared behaviour for every addressable-LED driver: a buffer of pixels
 * backed by the neutral LED-strip HAL, with pixel/fill/hsv/set/show/off/count. Driver classes
 * (Baremetal\Led\Driver\*) extend this and add only their __construct, which binds a descriptor.
 */
#include "php_led.h"
#include "SAPI.h"
#include "zend_exceptions.h"
#include "ext/spl/spl_exceptions.h"
#include "bm_board.h"

#define LED_MAX_STRIPS 16

zend_class_entry *led_device_ce;
static zend_class_entry *led_cap_ce;          /* Baremetal\Output\Led */
static zend_object_handlers led_handlers;
/* The live strips, to refuse a second strip on a GPIO (two RMT channels would fight over the pin). */
static led_object *s_strips[LED_MAX_STRIPS];

static led_object *led_strip_on(int pin)
{
    for (int i = 0; i < LED_MAX_STRIPS; i++) {
        if (s_strips[i] && s_strips[i]->pin == pin) {
            return s_strips[i];
        }
    }
    return NULL;
}

static void led_strip_forget(led_object *o)
{
    for (int i = 0; i < LED_MAX_STRIPS; i++) {
        if (s_strips[i] == o) {
            s_strips[i] = NULL;
        }
    }
    if (o->strip) {
        bm_ledstrip_del(o->strip);
        o->strip = NULL;
    }
    o->pin = -1;
    o->count = 0;
}

static bool led_strip_remember(led_object *o)
{
    for (int i = 0; i < LED_MAX_STRIPS; i++) {
        if (!s_strips[i]) {
            s_strips[i] = o;
            return true;
        }
    }
    return false;
}

zend_object *led_object_create(zend_class_entry *ce)
{
    led_object *o = zend_object_alloc(sizeof(led_object), ce);
    zend_object_std_init(&o->std, ce);
    object_properties_init(&o->std, ce);
    o->std.handlers = &led_handlers;
    o->strip = NULL;
    o->count = 0;
    o->channels = 3;
    o->pin = -1;
    return &o->std;
}

static void led_object_free(zend_object *obj)
{
    led_strip_forget(led_object_from(obj));   /* release the strip and its GPIO */
    zend_object_std_dtor(obj);
}

static led_object *this_led(zval *zthis)
{
    led_object *o = led_object_from(Z_OBJ_P(zthis));
    if (!o->strip) {
        zend_throw_exception(zend_ce_exception, "Led\\Device is not initialised", 0);
        return NULL;
    }
    return o;
}

static inline uint8_t clamp8(zend_long v)
{
    if (v < 0)   return 0;
    if (v > 255) return 255;
    return (uint8_t) v;
}

/* Integer HSV -> RGB. h wraps mod 360; s and v are 0..255. */
static void hsv2rgb(zend_long h, zend_long s, zend_long v, uint8_t *r, uint8_t *g, uint8_t *b)
{
    h = ((h % 360) + 360) % 360;
    if (s < 0) s = 0; else if (s > 255) s = 255;
    if (v < 0) v = 0; else if (v > 255) v = 255;

    zend_long region = h / 60;
    zend_long rem = (h - region * 60) * 255 / 60;
    zend_long p = v * (255 - s) / 255;
    zend_long q = v * (255 - s * rem / 255) / 255;
    zend_long t = v * (255 - s * (255 - rem) / 255) / 255;
    zend_long rr, gg, bb;

    switch (region) {
        case 0:  rr = v; gg = t; bb = p; break;
        case 1:  rr = q; gg = v; bb = p; break;
        case 2:  rr = p; gg = v; bb = t; break;
        case 3:  rr = p; gg = q; bb = v; break;
        case 4:  rr = t; gg = p; bb = v; break;
        default: rr = v; gg = p; bb = q; break;
    }
    *r = (uint8_t) rr;
    *g = (uint8_t) gg;
    *b = (uint8_t) bb;
}

/* Write one pixel into the strip buffer (does not flush). A 4-channel strip keeps W at 0. false (with an
 * exception) when the HAL refuses it. */
static bool led_put(led_object *o, uint32_t i, uint8_t r, uint8_t g, uint8_t b)
{
    int err = o->channels == 4 ? bm_ledstrip_set_pixel_rgbw(o->strip, i, r, g, b, 0)
                               : bm_ledstrip_set_pixel(o->strip, i, r, g, b);
    if (err != 0) {
        zend_throw_exception_ex(zend_ce_exception, 0, "LED write failed on GPIO %d (error %d)", o->pin, err);
        return false;
    }
    return true;
}

/* Flush the buffer to the wire (clear: all pixels to 0 first). false (with an exception) on failure. */
static bool led_flush(led_object *o, bool clear)
{
    int err = clear ? bm_ledstrip_clear(o->strip) : bm_ledstrip_refresh(o->strip);
    if (err != 0) {
        zend_throw_exception_ex(zend_ce_exception, 0, "LED refresh failed on GPIO %d (error %d)", o->pin, err);
        return false;
    }
    return true;
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_led_pixel, 0, 4, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, i, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, r, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, g, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, b, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_led_fill, 0, 3, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, r, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, g, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, b, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_led_hsv, 0, 4, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, i, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, h, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, s, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, v, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_led_set, 0, 3, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, r, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, g, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, b, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_led_show, 0, 0, IS_VOID, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_led_off, 0, 0, IS_VOID, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_led_count, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

PHP_METHOD(LedDevice, pixel)
{
    zend_long i, r, g, b;
    ZEND_PARSE_PARAMETERS_START(4, 4)
        Z_PARAM_LONG(i)
        Z_PARAM_LONG(r)
        Z_PARAM_LONG(g)
        Z_PARAM_LONG(b)
    ZEND_PARSE_PARAMETERS_END();
    led_object *o = this_led(ZEND_THIS);
    if (!o) {
        RETURN_THROWS();
    }
    if (i < 0 || (uint32_t) i >= o->count) {
        zend_argument_value_error(1, "is out of range for this strip");
        RETURN_THROWS();
    }
    if (!led_put(o, (uint32_t) i, clamp8(r), clamp8(g), clamp8(b))) {
        RETURN_THROWS();
    }
}

PHP_METHOD(LedDevice, fill)
{
    zend_long r, g, b;
    ZEND_PARSE_PARAMETERS_START(3, 3)
        Z_PARAM_LONG(r)
        Z_PARAM_LONG(g)
        Z_PARAM_LONG(b)
    ZEND_PARSE_PARAMETERS_END();
    led_object *o = this_led(ZEND_THIS);
    if (!o) {
        RETURN_THROWS();
    }
    for (uint32_t i = 0; i < o->count; i++) {
        if (!led_put(o, i, clamp8(r), clamp8(g), clamp8(b))) {
            RETURN_THROWS();
        }
    }
}

PHP_METHOD(LedDevice, hsv)
{
    zend_long i, h, s, v;
    ZEND_PARSE_PARAMETERS_START(4, 4)
        Z_PARAM_LONG(i)
        Z_PARAM_LONG(h)
        Z_PARAM_LONG(s)
        Z_PARAM_LONG(v)
    ZEND_PARSE_PARAMETERS_END();
    led_object *o = this_led(ZEND_THIS);
    if (!o) {
        RETURN_THROWS();
    }
    if (i < 0 || (uint32_t) i >= o->count) {
        zend_argument_value_error(1, "is out of range for this strip");
        RETURN_THROWS();
    }
    uint8_t r, g, b;
    hsv2rgb(h, s, v, &r, &g, &b);
    if (!led_put(o, (uint32_t) i, r, g, b)) {
        RETURN_THROWS();
    }
}

PHP_METHOD(LedDevice, set)
{
    zend_long r, g, b;
    ZEND_PARSE_PARAMETERS_START(3, 3)
        Z_PARAM_LONG(r)
        Z_PARAM_LONG(g)
        Z_PARAM_LONG(b)
    ZEND_PARSE_PARAMETERS_END();
    led_object *o = this_led(ZEND_THIS);
    if (!o) {
        RETURN_THROWS();
    }
    for (uint32_t i = 0; i < o->count; i++) {
        if (!led_put(o, i, clamp8(r), clamp8(g), clamp8(b))) {
            RETURN_THROWS();
        }
    }
    if (!led_flush(o, false)) {
        RETURN_THROWS();
    }
}

PHP_METHOD(LedDevice, show)
{
    ZEND_PARSE_PARAMETERS_NONE();
    led_object *o = this_led(ZEND_THIS);
    if (!o) {
        RETURN_THROWS();
    }
    if (!led_flush(o, false)) {
        RETURN_THROWS();
    }
}

PHP_METHOD(LedDevice, off)
{
    ZEND_PARSE_PARAMETERS_NONE();
    led_object *o = this_led(ZEND_THIS);
    if (!o) {
        RETURN_THROWS();
    }
    if (!led_flush(o, true)) {   /* all pixels to 0 and flush */
        RETURN_THROWS();
    }
}

PHP_METHOD(LedDevice, count)
{
    ZEND_PARSE_PARAMETERS_NONE();
    led_object *o = led_object_from(Z_OBJ_P(ZEND_THIS));
    RETURN_LONG((zend_long) o->count);
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_led_onboard, 0, 0, IS_STATIC, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, block, IS_STRING, 0, "'led'")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, count, IS_LONG, 0, "1")
ZEND_END_ARG_INFO()

PHP_METHOD(LedDevice, onboard);   /* defined after led_construct() */

static const zend_function_entry led_device_methods[] = {
    PHP_ME(LedDevice, onboard, arginfo_led_onboard, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(LedDevice, pixel, arginfo_led_pixel, ZEND_ACC_PUBLIC)
    PHP_ME(LedDevice, fill,  arginfo_led_fill,  ZEND_ACC_PUBLIC)
    PHP_ME(LedDevice, hsv,   arginfo_led_hsv,   ZEND_ACC_PUBLIC)
    PHP_ME(LedDevice, set,   arginfo_led_set,   ZEND_ACC_PUBLIC)
    PHP_ME(LedDevice, show,  arginfo_led_show,  ZEND_ACC_PUBLIC)
    PHP_ME(LedDevice, off,   arginfo_led_off,   ZEND_ACC_PUBLIC)
    PHP_ME(LedDevice, count, arginfo_led_count, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

void led_capability_register(void)
{
    zend_class_entry ce;
    INIT_NS_CLASS_ENTRY(ce, "Baremetal\\Output", "Led", NULL);
    led_cap_ce = zend_register_internal_interface(&ce);
}

void led_device_class_register(void)
{
    zend_class_entry ce;
    INIT_NS_CLASS_ENTRY(ce, "Baremetal\\Led", "Device", led_device_methods);
    led_device_ce = zend_register_internal_class(&ce);
    led_device_ce->ce_flags |= ZEND_ACC_EXPLICIT_ABSTRACT_CLASS;   /* only the driver classes are built */
    led_device_ce->create_object = led_object_create;
    if (led_cap_ce) {
        zend_class_implements(led_device_ce, 1, led_cap_ce);
    }

    memcpy(&led_handlers, zend_get_std_object_handlers(), sizeof(zend_object_handlers));
    led_handlers.offset = XtOffsetOf(led_object, std);
    led_handlers.free_obj = led_object_free;
    led_handlers.clone_obj = NULL;   /* a copy would not own the strip: clone throws */
}

void led_driver_classes_register(void)
{
    for (size_t i = 0; i < led_drivers_count; i++) {
        const led_driver_desc_t *desc = led_drivers[i];
        if (!desc || !desc->php_class) {
            continue;
        }
        zend_string *fqn = zend_strpprintf(0, "Baremetal\\Led\\Driver\\%s", desc->php_class);
        zend_class_entry ce;
        INIT_CLASS_ENTRY_EX(ce, ZSTR_VAL(fqn), ZSTR_LEN(fqn), desc->methods);
        zend_class_entry *dce = zend_register_internal_class_ex(&ce, led_device_ce);
        zend_string_release(fqn);
        dce->create_object = led_object_create;

        zend_declare_class_constant_long(dce, "GRB", sizeof("GRB") - 1, LED_ORDER_GRB);
        zend_declare_class_constant_long(dce, "RGB", sizeof("RGB") - 1, LED_ORDER_RGB);
        if (desc->channels == 4) {
            zend_declare_class_constant_long(dce, "GRBW", sizeof("GRBW") - 1, LED_ORDER_GRBW);
            zend_declare_class_constant_long(dce, "RGBW", sizeof("RGBW") - 1, LED_ORDER_RGBW);
        }
    }
}

/* The one way to build a strip: the constructors and onboard() both end here. Throws on failure. */
static void led_construct(zend_object *obj, const led_driver_desc_t *desc, zend_long pin, zend_long count,
                          bool order_is_null, zend_long order)
{
    if (pin < 0) {
        zend_argument_value_error(1, "must be a valid GPIO");
        return;
    }
    if (count < 1) {
        zend_argument_value_error(2, "must be at least 1");
        return;
    }
    if (order_is_null) {
        order = desc->default_order;
    } else if (order < LED_ORDER_GRB || order > (desc->channels == 4 ? LED_ORDER_RGBW : LED_ORDER_RGB)) {
        const char *msg = desc->channels == 4 ? "must be one of the GRB, RGB, GRBW, RGBW constants"
                                              : "must be one of the GRB, RGB constants";
        zend_argument_value_error(3, "%s", msg);
        return;
    }

    led_object *o = led_object_from(obj);
    led_strip_forget(o);   /* a second __construct replaces the strip */
    if (led_strip_on((int) pin)) {
        zend_throw_exception_ex(zend_ce_exception, 0,
            "cannot init %s: GPIO %d is already used by another LED strip", desc->name, (int) pin);
        return;
    }
    o->strip = bm_ledstrip_new((int) pin, (uint32_t) count, desc->model, (int) order);
    if (!o->strip) {
        zend_throw_exception_ex(zend_ce_exception, 0,
            "cannot init %s on GPIO %d", desc->name, (int) pin);
        return;
    }
    o->pin = (int) pin;
    o->count = (uint32_t) count;
    /* The order, not the driver, says how many bytes a pixel takes: an SK6812 can be wired as RGB. */
    o->channels = order == LED_ORDER_GRBW || order == LED_ORDER_RGBW ? 4 : 3;
    if (!led_strip_remember(o)) {
        led_strip_forget(o);
        zend_throw_exception_ex(zend_ce_exception, 0,
            "cannot init %s on GPIO %d: %d LED strips are already open", desc->name, (int) pin, LED_MAX_STRIPS);
        return;
    }
    /* Start dark, except while serving an HTTP request: in web-server every request builds its strips
     * again, and the LEDs keep what the last request showed. */
    if (SG(request_info).request_method == NULL && !led_flush(o, true)) {
        led_strip_forget(o);
        return;
    }
}

void led_ctor(INTERNAL_FUNCTION_PARAMETERS, const led_driver_desc_t *desc)
{
    zend_long pin, count = 1, order = 0;
    zend_bool order_is_null = 1;
    ZEND_PARSE_PARAMETERS_START(1, 3)
        Z_PARAM_LONG(pin)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(count)
        Z_PARAM_LONG_OR_NULL(order, order_is_null)
    ZEND_PARSE_PARAMETERS_END();

    led_construct(Z_OBJ_P(ZEND_THIS), desc, pin, count, order_is_null, order);
}

static const led_driver_desc_t *led_desc_of(const zend_class_entry *ce)
{
    static const char prefix[] = "Baremetal\\Led\\Driver\\";
    const size_t plen = sizeof(prefix) - 1;
    for (; ce; ce = ce->parent) {
        for (size_t i = 0; i < led_drivers_count; i++) {
            const led_driver_desc_t *d = led_drivers[i];
            if (d && d->php_class && ZSTR_LEN(ce->name) == plen + strlen(d->php_class)
                && strncasecmp(ZSTR_VAL(ce->name), prefix, plen) == 0
                && strcasecmp(ZSTR_VAL(ce->name) + plen, d->php_class) == 0) {
                return d;
            }
        }
    }
    return NULL;
}

PHP_METHOD(LedDevice, onboard)
{
    char *block = "led";
    size_t block_len = sizeof("led") - 1;
    zend_long count = 1;
    ZEND_PARSE_PARAMETERS_START(0, 2)
        Z_PARAM_OPTIONAL
        Z_PARAM_STRING(block, block_len)
        Z_PARAM_LONG(count)
    ZEND_PARSE_PARAMETERS_END();

    zend_class_entry *ce = zend_get_called_scope(execute_data);
    const led_driver_desc_t *desc = ce && !(ce->ce_flags & ZEND_ACC_EXPLICIT_ABSTRACT_CLASS)
                                        ? led_desc_of(ce) : NULL;
    if (!desc) {
        zend_throw_error(NULL, "Cannot instantiate abstract class %s", ce ? ZSTR_VAL(ce->name) : "Baremetal\\Led\\Device");
        RETURN_THROWS();
    }

    const char *id = bm_board_id();
    const char *type = bm_board_type(block);
    if (!type) {
        zend_throw_exception_ex(spl_ce_RuntimeException, 0, "board '%s' has no '%s' block", id, block);
        RETURN_THROWS();
    }
    if (strcmp(type, desc->name) != 0) {
        zend_throw_exception_ex(spl_ce_RuntimeException, 0, "board '%s' has a %s of type '%s', not '%s'",
            id, block, type, desc->name);
        RETURN_THROWS();
    }
    int pin;
    if (!bm_board_int(block, "pin", &pin)) {
        zend_throw_exception_ex(spl_ce_RuntimeException, 0, "board '%s': %s.pin is missing", id, block);
        RETURN_THROWS();
    }
    if (pin < 0) {
        zend_throw_exception_ex(spl_ce_RuntimeException, 0, "board '%s': %s.pin must be a valid GPIO", id, block);
        RETURN_THROWS();
    }
    const char *name = bm_board_str(block, "order");
    bool order_is_null = name == NULL;
    zend_long order = 0;
    if (name) {
        if (strcmp(name, "grb") == 0)       order = LED_ORDER_GRB;
        else if (strcmp(name, "rgb") == 0)  order = LED_ORDER_RGB;
        else if (strcmp(name, "grbw") == 0) order = LED_ORDER_GRBW;
        else if (strcmp(name, "rgbw") == 0) order = LED_ORDER_RGBW;
        else {
            zend_throw_exception_ex(spl_ce_RuntimeException, 0,
                "board '%s': %s.order must be grb, rgb, grbw or rgbw", id, block);
            RETURN_THROWS();
        }
    }

    if (!order_is_null && order > (desc->channels == 4 ? LED_ORDER_RGBW : LED_ORDER_RGB)) {
        zend_throw_exception_ex(spl_ce_RuntimeException, 0, "board '%s': %s.order '%s' is not supported by %s",
            id, block, name, desc->name);
        RETURN_THROWS();
    }

    object_init_ex(return_value, ce);
    led_construct(Z_OBJ_P(return_value), desc, pin, count, order_is_null, order);
    if (EG(exception)) {
        zval_ptr_dtor(return_value);
        ZVAL_NULL(return_value);   /* the caller frees an unused result: not the object freed here */
        RETURN_THROWS();
    }
}
