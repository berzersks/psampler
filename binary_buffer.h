#ifndef PSAMPLER_BINARY_BUFFER_H
#define PSAMPLER_BINARY_BUFFER_H

#include "php.h"

static inline bool psampler_delayed_oom_pending(void)
{
#ifdef ZEND_HAS_OOM
    return EG(delayed_oom).state == ZEND_OOM_STATE_PENDING;
#else
    return false;
#endif
}

PHP_FUNCTION(psampler_binary_slice);
PHP_FUNCTION(psampler_rtp_parse);

void psampler_binary_registry_init(void);
void psampler_binary_registry_shutdown(void);

#endif
