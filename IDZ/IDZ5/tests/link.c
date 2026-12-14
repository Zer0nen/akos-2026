/* Тестовая линия между одним клиентом и сервером на 127.0.0.1.
   Теряем первую команду, первый результат и END. Отправляем старую
   команду после следующей, а результаты дублируем. */
#include <arpa/inet.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc != 2) return 1;
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct sockaddr_in server = local, client = local;
    server.sin_port = htons((unsigned short)atoi(argv[1]));
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    socklen_t len = sizeof local;
    if (fd < 0 || bind(fd, (struct sockaddr *)&local, len) < 0 ||
        getsockname(fd, (struct sockaddr *)&local, &len) < 0) return 1;
    dprintf(1, "PORT %u\n", ntohs(local.sin_port));
    char packet[1201], old[1201] = "";
    bool lost_result = false, lost_end = false, reordered = false;
    for (;;) {
        struct sockaddr_in from;
        ssize_t n = recvfrom(fd, packet, 1200, 0, (struct sockaddr *)&from, &len);
        if (n <= 0) return 1;
        packet[n] = 0;
        if (from.sin_port == server.sin_port) {
            if (!*old && strstr(packet, "\nACT ")) {
                strcpy(old, packet);
                dprintf(1, "Потеря ACT\n");
                continue;
            }
            if (!lost_end && strstr(packet, "\nEND ")) {
                lost_end = true;
                dprintf(1, "Потеря END\n");
                continue;
            }
            sendto(fd, packet, n, 0, (struct sockaddr *)&client, len);
            if (*old && !reordered && strstr(packet, "\nACT ") && strcmp(old, packet)) {
                sendto(fd, old, strlen(old), 0, (struct sockaddr *)&client, len);
                reordered = true;
                dprintf(1, "Запоздалый дубль ACT\n");
            }
        } else {
            client = from;
            int done;
            if (sscanf(packet, "ACK %*d %*d %d", &done) == 1 && done > 0) {
                if (!lost_result) {
                    lost_result = true;
                    dprintf(1, "Потеря результата\n");
                    continue;
                }
                sendto(fd, packet, n, 0, (struct sockaddr *)&server, len);
            }
            sendto(fd, packet, n, 0, (struct sockaddr *)&server, len);
        }
    }
}
