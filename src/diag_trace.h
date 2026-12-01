/* Diagnostic branch only: an in-memory event ring, dumped when the closing-window test fails. */
#ifndef KEEL_DIAG_TRACE_H
#define KEEL_DIAG_TRACE_H
void kl_diag(const char *tag, long long a, long long b, long long c, long long d);
void kl_diag_dump(void);
#endif
