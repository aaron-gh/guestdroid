#ifndef GDSTUB_GDLOG_H
#define GDSTUB_GDLOG_H
enum { GDLOG_INFO = 4, GDLOG_WARN = 5, GDLOG_ERROR = 6 };
extern const char *prog_tag;
void gdlog(int prio, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#endif
