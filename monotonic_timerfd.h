#ifndef PSAMPLER_MONOTONIC_TIMERFD_H
#define PSAMPLER_MONOTONIC_TIMERFD_H

#if defined(PSAMPLER_HAVE_TIMERFD) && SIZEOF_ZEND_LONG == 8
#define PSAMPLER_MONOTONIC_TIMERFD 1
void psampler_register_monotonic_timerfd_class(void);
#endif

#endif
