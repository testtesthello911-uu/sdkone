/* ainoise.h — RNNoise noise suppression aufilt (see ainoise.c). */
#ifndef AINOISE_H
#define AINOISE_H

/* Register the "ainoise" aufilt in the global aufilt list (enabled
 * by aufilt_register). Call once from baresipsip_engine_init().
 * Always safe to call; without HAVE_RNNOISE it is a no-op that
 * still returns 0 (the filter is then not present). */
int ainoise_register(void);

#endif /* AINOISE_H */
