/* kaze_kir_http.h — optional hosted HTTP bridge for Plan 35 KIR runtime. */
#ifndef KAZE_KIR_HTTP_H
#define KAZE_KIR_HTTP_H

#ifdef __cplusplus
extern "C" {
#endif

/* Register http_fetch on top of any already-registered extension dispatcher. */
void kz_kir_http_register(void);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_KIR_HTTP_H */
