#ifndef GARDEN5_NET_H
#define GARDEN5_NET_H

#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>

/* Даже снимок 30 x 30 передаётся целиком с запасом на заголовок. */
enum { PACKET = 1200, LINE_CAP = 1024, RETRY_MS = 100, PULSE_MS = 250,
       PEER_TIMEOUT = 1800, SERVER_TIMEOUT = 4000, FINISH_IDLE_MS = 2000 };

extern volatile sig_atomic_t interrupted;
int signals_init(void);
long long monotonic_ms(void);
int udp_open(const char *ip, int port, bool server);
int port_number(const char *arg, int minimum, int *port);
int receive_packet(int fd, struct sockaddr_in *from, char buf[PACKET + 1]);
bool next_number(char **rest, int *value);

#endif
