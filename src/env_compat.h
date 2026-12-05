/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The EXMBO_* names replaced EXMBO_*: one call at start-up keeps old wrappers working. */
#ifndef EXMBO_ENV_COMPAT_H
#define EXMBO_ENV_COMPAT_H

#ifdef __cplusplus
extern "C" {
#endif

/* Applies the SANCTUARY_* -> EXMBO_* rules from the fixed name list: an empty EXMBO_<name> is
 * unset, LAN/UPnP keep the restrictive value, and a security path set differently under both
 * spellings is refused. Prints one deprecation note. The legacy variables are left untouched
 * (child processes may still read them), and a new name set by the caller wins when it is not
 * empty. Safe to call more than once. */
void exmbo_env_compat(void);

#ifdef __cplusplus
}
#endif

#endif
