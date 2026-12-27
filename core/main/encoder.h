/* Quadrature encoder on the hardware pulse counter (PCNT), ADR 0005. */
#ifndef CORE_ENCODER_H
#define CORE_ENCODER_H

#include <stdint.h>

void encoder_init(void);
/* Counts since the last call (x4, forward +). Call from one task only. */
int32_t encoder_read(void);

#endif /* CORE_ENCODER_H */
