#pragma once
#include "lib/thread.h"
typedef thread_mutex mbedtls_platform_mutex_t;
typedef _Atomic unsigned mbedtls_platform_condition_variable_t;
