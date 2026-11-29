#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "php.h"
#include "monotonic_timerfd.h"

#ifdef PSAMPLER_MONOTONIC_TIMERFD
#include "Zend/zend_exceptions.h"
#include "ext/spl/spl_exceptions.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/timerfd.h>
#include <unistd.h>

#define TIMERFD_NS_PER_SECOND 1000000000

typedef struct {
    int fd;
    zend_bool initialized;
    zend_object std;
} monotonic_timerfd_object;

static zend_object_handlers monotonic_timerfd_handlers;

static inline monotonic_timerfd_object *monotonic_timerfd_from_object(zend_object *object)
{
    return (monotonic_timerfd_object *) ((char *) object
        - XtOffsetOf(monotonic_timerfd_object, std));
}

static zend_object *monotonic_timerfd_create(zend_class_entry *ce)
{
    monotonic_timerfd_object *timer = zend_object_alloc(sizeof(*timer), ce);
    timer->fd = -1;
    timer->initialized = 0;
    zend_object_std_init(&timer->std, ce);
    object_properties_init(&timer->std, ce);
    timer->std.handlers = &monotonic_timerfd_handlers;
    return &timer->std;
}

static void monotonic_timerfd_release(monotonic_timerfd_object *timer)
{
    int fd = timer->fd;
    if (fd >= 0) {
        /* On Linux the descriptor is released even if close() reports EINTR. */
        timer->fd = -1;
        close(fd);
    }
}

static void monotonic_timerfd_free(zend_object *object)
{
    monotonic_timerfd_object *timer = monotonic_timerfd_from_object(object);
    monotonic_timerfd_release(timer);
    zend_object_std_dtor(&timer->std);
}

static int monotonic_timerfd_open_fd(zend_object *object)
{
    int fd = monotonic_timerfd_from_object(object)->fd;
    if (UNEXPECTED(fd < 0)) {
        zend_throw_error(NULL, "MonotonicTimerFd is closed");
    }
    return fd;
}

static void monotonic_timerfd_syscall_error(const char *operation, int error)
{
    zend_throw_exception_ex(spl_ce_RuntimeException, error,
        "%s failed (errno %d)", operation, error);
}

static zend_result monotonic_timerfd_set(int fd, int flags, const struct itimerspec *value)
{
    int status;
    do {
        status = timerfd_settime(fd, flags, value, NULL);
    } while (status < 0 && errno == EINTR);
    if (UNEXPECTED(status < 0)) {
        monotonic_timerfd_syscall_error("timerfd_settime", errno);
        return FAILURE;
    }
    return SUCCESS;
}

PHP_METHOD(MonotonicTimerFd, __construct)
{
    ZEND_PARSE_PARAMETERS_NONE();

    monotonic_timerfd_object *timer = monotonic_timerfd_from_object(Z_OBJ_P(ZEND_THIS));
    if (UNEXPECTED(timer->initialized)) {
        zend_throw_error(NULL, "MonotonicTimerFd cannot be reinitialized");
        RETURN_THROWS();
    }

    int fd;
    do {
        fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (UNEXPECTED(fd < 0)) {
        monotonic_timerfd_syscall_error("timerfd_create", errno);
        RETURN_THROWS();
    }
    timer->fd = fd;
    timer->initialized = 1;
}

PHP_METHOD(MonotonicTimerFd, fd)
{
    ZEND_PARSE_PARAMETERS_NONE();
    int fd = monotonic_timerfd_open_fd(Z_OBJ_P(ZEND_THIS));
    if (UNEXPECTED(fd < 0)) {
        RETURN_THROWS();
    }
    RETURN_LONG(fd);
}

PHP_METHOD(MonotonicTimerFd, armAbsoluteNs)
{
    zend_long deadline_ns;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(deadline_ns)
    ZEND_PARSE_PARAMETERS_END();

    int fd = monotonic_timerfd_open_fd(Z_OBJ_P(ZEND_THIS));
    if (UNEXPECTED(fd < 0)) {
        RETURN_THROWS();
    }
    if (UNEXPECTED(deadline_ns <= 0)) {
        zend_argument_value_error(1, "must be greater than 0");
        RETURN_THROWS();
    }

    zend_long seconds = deadline_ns / TIMERFD_NS_PER_SECOND;
    struct itimerspec value = {0};
    value.it_value.tv_sec = (time_t) seconds;
    if (UNEXPECTED((zend_long) value.it_value.tv_sec != seconds)) {
        zend_argument_value_error(1, "cannot be represented by the system timer");
        RETURN_THROWS();
    }
    value.it_value.tv_nsec = (long) (deadline_ns % TIMERFD_NS_PER_SECOND);
    if (monotonic_timerfd_set(fd, TFD_TIMER_ABSTIME, &value) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(MonotonicTimerFd, disarm)
{
    ZEND_PARSE_PARAMETERS_NONE();

    int fd = monotonic_timerfd_open_fd(Z_OBJ_P(ZEND_THIS));
    if (UNEXPECTED(fd < 0)) {
        RETURN_THROWS();
    }
    const struct itimerspec value = {0};
    if (monotonic_timerfd_set(fd, 0, &value) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(MonotonicTimerFd, consume)
{
    ZEND_PARSE_PARAMETERS_NONE();

    int fd = monotonic_timerfd_open_fd(Z_OBJ_P(ZEND_THIS));
    if (UNEXPECTED(fd < 0)) {
        RETURN_THROWS();
    }
    uint64_t expirations;
    ssize_t bytes;
    do {
        bytes = read(fd, &expirations, sizeof(expirations));
    } while (bytes < 0 && errno == EINTR);

    if (bytes < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            RETURN_FALSE;
        }
        monotonic_timerfd_syscall_error("timerfd read", errno);
        RETURN_THROWS();
    }
    if (UNEXPECTED(bytes != (ssize_t) sizeof(expirations) || expirations == 0)) {
        zend_throw_exception(spl_ce_RuntimeException, "Invalid timerfd expiration read", 0);
        RETURN_THROWS();
    }
    RETURN_TRUE;
}

PHP_METHOD(MonotonicTimerFd, close)
{
    ZEND_PARSE_PARAMETERS_NONE();
    monotonic_timerfd_release(monotonic_timerfd_from_object(Z_OBJ_P(ZEND_THIS)));
}

ZEND_BEGIN_ARG_INFO_EX(arginfo_monotonic_timerfd_construct, 0, 0, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_monotonic_timerfd_fd, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_monotonic_timerfd_arm, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, deadlineNs, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_monotonic_timerfd_consume, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_monotonic_timerfd_void, 0, 0, IS_VOID, 0)
ZEND_END_ARG_INFO()

static const zend_function_entry monotonic_timerfd_methods[] = {
    PHP_ME(MonotonicTimerFd, __construct, arginfo_monotonic_timerfd_construct, ZEND_ACC_PUBLIC)
    PHP_ME(MonotonicTimerFd, fd, arginfo_monotonic_timerfd_fd, ZEND_ACC_PUBLIC)
    PHP_ME(MonotonicTimerFd, armAbsoluteNs, arginfo_monotonic_timerfd_arm, ZEND_ACC_PUBLIC)
    PHP_ME(MonotonicTimerFd, disarm, arginfo_monotonic_timerfd_void, ZEND_ACC_PUBLIC)
    PHP_ME(MonotonicTimerFd, consume, arginfo_monotonic_timerfd_consume, ZEND_ACC_PUBLIC)
    PHP_ME(MonotonicTimerFd, close, arginfo_monotonic_timerfd_void, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

void psampler_register_monotonic_timerfd_class(void)
{
    zend_class_entry ce;
    memcpy(&monotonic_timerfd_handlers, &std_object_handlers, sizeof(zend_object_handlers));
    monotonic_timerfd_handlers.offset = XtOffsetOf(monotonic_timerfd_object, std);
    monotonic_timerfd_handlers.free_obj = monotonic_timerfd_free;
    monotonic_timerfd_handlers.clone_obj = NULL;

    INIT_CLASS_ENTRY(ce, "MonotonicTimerFd", monotonic_timerfd_methods);
    zend_class_entry *timerfd_ce = zend_register_internal_class(&ce);
    timerfd_ce->create_object = monotonic_timerfd_create;
    timerfd_ce->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NOT_SERIALIZABLE | ZEND_ACC_NO_DYNAMIC_PROPERTIES;
}
#endif
