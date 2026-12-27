/*
 * NamiOS bring-up poke command registry (SYS-12 step 5).
 *
 * Drivers register single-letter ops ('a','b','c','f','t','v','w') or
 * "p <word>" subcommands with core/sweet_poke.c so bring-up debug code does
 * not name hardware drivers directly.
 */
#ifndef _NAMI_POKE_H_
#define _NAMI_POKE_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*nami_poke_fn)(const char *args, const char *end);

void nami_poke_register_op(char op, bool word_only, nami_poke_fn fn);
void nami_poke_register_p_cmd(const char *name, nami_poke_fn fn);
void nami_poke_register_p_fallback(nami_poke_fn fn);
bool nami_poke_num(const char **p, const char *end, uint64_t *out);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_POKE_H_ */
