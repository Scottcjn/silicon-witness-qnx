/* silicon-witness: measure this target and write a JSON evidence report.
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef SILICON_WITNESS_H
#define SILICON_WITNESS_H
#include <stddef.h>
#include <stdio.h>

/* Runs every check (several seconds) and writes one JSON line to out.
   Returns 0 on success, or -1 if a measurement or the write failed; a
   failed measurement writes nothing. Not thread-safe. Saves and restores
   the calling thread's scheduling policy and priority. */
int witness_report(FILE *out);

/* Same, into a malloc'd buffer the caller frees (QNX 8 has no
   open_memstream). Returns 0, or -1 if a measurement failed or memory ran
   out; *buf is untouched then. */
int witness_report_mem(char **buf, size_t *len);

#endif
