#include "net.h"
#include "garden.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

volatile sig_atomic_t interrupted;

static void on_signal(int number) { interrupted = number; }

int signals_init(void) {
    struct sigaction action = {.sa_handler = on_signal};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) < 0 || sigaction(SIGTERM, &action, NULL) < 0) return -1;
    action.sa_handler = SIG_IGN;
    return sigaction(SIGPIPE, &action, NULL);
}

long long monotonic_ms(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) return -1;
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

int port_number(const char *arg, int minimum, int *port) {
    return parse_int(arg, port) == 0 && *port >= minimum && *port <= 65535 ? 0 : -1;
}

int udp_open(const char *ip, int port, bool server) {
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((unsigned short)port)};
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        errno = EINVAL;
        return -1;
    }
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    /* connect у клиента UDP только задаёт адрес и фильтрует входящие пакеты. */
    struct sockaddr *p = (struct sockaddr *)&addr;
    if ((server ? bind(fd, p, sizeof addr) : connect(fd, p, sizeof addr)) == 0) return fd;
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

/* Linux с MSG_TRUNC возвращает исходный размер даже при усечении. */
int receive_packet(int fd, struct sockaddr_in *from, char buf[PACKET + 1]) {
    socklen_t len = sizeof *from;
    ssize_t n = recvfrom(fd, buf, PACKET, MSG_TRUNC, (struct sockaddr *)from, from ? &len : NULL);
    if (n < 0) return -1;
    if (!n || n > PACKET || memchr(buf, 0, (size_t)n)) return 0;
    buf[n] = 0;
    return (int)n;
}

bool next_number(char **rest, int *value) {
    char *word = strtok_r(NULL, " ", rest);
    return word && parse_int(word, value) == 0;
}
