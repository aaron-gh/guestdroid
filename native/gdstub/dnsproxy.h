#ifndef GDSTUB_DNSPROXY_H
#define GDSTUB_DNSPROXY_H
/* Answers one dnsproxyd client (a thread of its own; closes FD). */
void dnsproxy_client(int fd);
#endif
