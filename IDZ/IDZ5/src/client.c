#include "garden.h"
#include "net.h"
#include <errno.h>
#include <limits.h>
#include <sys/random.h>
#include <poll.h>
#include <stdio.h>
#include <ctype.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    int rows, cols, done, total, position[2], status[2];
    char cells[CELLS + 1], left[CELLS + 1];
    int left_cols;
    bool animate, summary, ended;
    char recent[4][256];
} View;

static bool read_map(char **rest, int rows, int cols, const char *symbols, char cells[CELLS + 1]) {
    char *map = strtok_r(NULL, " ", rest);
    if (rows < 1 || rows > SIDE || cols < 1 || cols > SIDE ||
        !map || strspn(map, symbols) != (size_t)(rows * cols) ||
        strlen(map) != (size_t)(rows * cols) || strtok_r(NULL, " ", rest)) return false;
    strcpy(cells, map);
    return true;
}

static bool read_view(View *v, char **rest) {
    View prev = *v;
    if (!next_number(rest, &v->rows) || !next_number(rest, &v->cols) ||
        !next_number(rest, &v->done) || !next_number(rest, &v->total) ||
        !next_number(rest, &v->position[0]) || !next_number(rest, &v->status[0]) ||
        !next_number(rest, &v->position[1]) || !next_number(rest, &v->status[1]) ||
        !read_map(rest, v->rows, v->cols, ".#+", v->cells)) return false;
    int count = v->rows * v->cols;
    if (v->left_cols || v->total < 2 || v->done > v->total) return false;
    if (prev.rows && (prev.rows != v->rows || prev.cols != v->cols || prev.total != v->total))
        return false;
    for (int id = 0; id < 2; ++id) {
        int pos = v->position[id];
        if (pos < -1 || pos >= count || v->status[id] < READY || v->status[id] > OFFLINE ||
            (pos == -1) != (v->status[id] == FINISHED) ||
            (pos >= 0 && (v->cells[pos] == '#' || pos == v->position[1 - id]))) return false;
    }
    int done = 0, free_cells = 0;
    for (int i = 0; i < count; ++i) {
        char cell = v->cells[i];
        /* Препятствия неподвижны, результат обработки не исчезает. */
        if (prev.rows && prev.cells[i] != cell && !(prev.cells[i] == '.' && cell == '+'))
            return false;
        done += cell == '+';
        free_cells += cell != '#';
    }
    return done == v->done && v->total <= free_cells;
}

/* У садовника LEFT содержит только его часть плана. Наблюдатель и
   повтор журнала получают полную карту и могут проверить весь остаток. */
static bool read_left(View *v, char **rest) {
    int rows, cols;
    if (v->left_cols || !next_number(rest, &rows) || !next_number(rest, &cols) ||
        !read_map(rest, rows, cols, "-ru", v->left)) return false;
    v->left_cols = cols;
    if (!v->rows) return true;
    if (rows != v->rows || cols != v->cols ||
        v->status[0] != FINISHED || v->status[1] != FINISHED) return false;
    int remaining = 0;
    for (int i = 0; i < rows * cols; ++i) {
        if ((v->cells[i] == '.') != (v->left[i] != '-')) return false;
        remaining += v->left[i] == 'r';
    }
    return remaining == v->total - v->done;
}

/* В итоговой строке важны только четыре числа и их порядок. */
static bool valid_summary(const View *v, const char *text) {
    char numbers[256], *rest = numbers;
    snprintf(numbers, sizeof numbers, "%s", text);
    for (char *p = numbers; *p; ++p)
        if (!isdigit((unsigned char)*p) && *p != '-') *p = ' ';

    int done, total, first, second;
    return next_number(&rest, &done) && done == v->done &&
           next_number(&rest, &total) && total == v->total &&
           next_number(&rest, &first) && first >= 0 && first <= done &&
           next_number(&rest, &second) && second == done - first &&
           !strtok_r(NULL, " ", &rest);
}

static int show(const View *v) {
    static const char *status[] = {"готов", "в пути", "обрабатывает", "ожидает", "закончил", "нет связи"};
    if (v->animate) dprintf(1, "\033[H\033[JСад    . свободно    # препятствие    + обработано\n\n");
    if (dprintf(1, "Обработано %d из %d.  1: %s  |  2: %s\n", v->done, v->total,
                status[v->status[0]], status[v->status[1]]) < 0 ||
        draw_garden(1, v->rows, v->cols, v->cells, v->position) < 0) return -1;
    if (v->animate) for (int i = 0; i < 4; ++i)
        if (*v->recent[i]) dprintf(1, "%s\n", v->recent[i]);
    return 0;
}

/* Один обработчик для живой трансляции и повторного просмотра журнала. */
static int display(View *v, char *line) {
    char *rest, *type = strtok_r(line, " ", &rest);
    if (!type) return 1;
    if (!strcmp(type, "INFO")) {
        if (!*rest || strlen(rest) >= sizeof v->recent[0]) return 1;
        if (v->left_cols) {
            if (!v->rows || v->summary || !valid_summary(v, rest)) return 1;
            v->summary = true;
        }
        if (v->animate && !v->left_cols) {
            memmove(v->recent, v->recent + 1, 3 * sizeof v->recent[0]);
            strcpy(v->recent[3], rest);
        } else if (dprintf(1, "%s\n", rest) < 0) return 1;
    } else if (!strcmp(type, "VIEW")) {
        if (!read_view(v, &rest) || show(v) < 0) return 1;
    } else if (!strcmp(type, "LEFT")) {
        if (!read_left(v, &rest)) return 1;
    } else if (!strcmp(type, "END")) {
        int code;
        if (!v->left_cols || !next_number(&rest, &code) || strtok_r(NULL, " ", &rest)) return 1;
        if (code != 0 && code != 1 && code != 2 && code != 130 && code != 143) return 1;
        if (v->rows) {
            if (!v->summary) return 1;
            if (code == 0 && v->done != v->total) return 1;
            if (code == 2 && v->done == v->total) return 1;
        }
        if (describe_remaining(1, v->left_cols, v->left) < 0) return 1;
        v->ended = true;
        dprintf(1, "Сервер завершил сеанс: %s (код %d).\n", end_reason(code), code);
        return code;
    } else return 1;
    return -1;
}

#ifdef OBSERVER
static int replay(const char *file, int delay) {
    FILE *log = fopen(file, "r");
    if (!log) { perror(file); return 1; }
    View v = {.animate = isatty(1)};
    char line[LINE_CAP];
    int result = -1;
    while (!interrupted && fgets(line, sizeof line, log)) {
        bool frame = !strncmp(line, "VIEW ", 5);
        char *end = strchr(line, '\n');
        if (!end) break;
        *end = 0;
        if (*line == ' ') break;
        if (!strncmp(line, "END ", 4) &&
            (!v.rows || fgetc(log) != EOF || ferror(log))) break;
        result = display(&v, line);
        if (result >= 0) break;
        if (frame && delay) poll(NULL, 0, delay);
    }
    fclose(log);
    if (interrupted) return 128 + interrupted;
    if (!v.rows || !v.ended) result = -1;
    if (result < 0) dprintf(2, "Журнал неполный или повреждён.\n");
    return result < 0 ? 1 : result;
}
#endif

typedef struct {
    int key, role, seq;  // идентификатор запуска, роль, номер принятого пакета
    int ticket, done;  // текущее действие и последнее завершённое
    long long due, pulse, last_reply;
    View view;
} Client;

static void acknowledge(int fd, Client *c) {
    char msg[80];
    if (c->seq) snprintf(msg, sizeof msg, "ACK %d %d %d", c->key, c->seq, c->done);
    else snprintf(msg, sizeof msg, "HELLO %d %d", c->key, c->role);
    send(fd, msg, strlen(msg), 0);
    c->pulse = monotonic_ms() + PULSE_MS;
}

static int handle(int fd, Client *c, char *packet) {
    char *body = strchr(packet, '\n'), *rest;
    if (!body) return -1;
    *body++ = 0;
    int key, seq;
    char *token = strtok_r(packet, " ", &rest);
    if (!token || parse_int(token, &key) || key != c->key ||
        !next_number(&rest, &seq) || strtok_r(NULL, " ", &rest)) return -1;
    c->last_reply = monotonic_ms();
    if (seq == 0) {
        if (!strncmp(body, "ERR ", 4)) { dprintf(2, "%s\n", body + 4); return 1; }
        return -1;
    }
    /* Повторный пакет подтверждаем снова, не перезапуская таймер действия. */
    if (seq != c->seq + 1) { acknowledge(fd, c); return -1; }
    if (!*body || body[strlen(body) - 1] != '\n') return -1;
    c->seq = seq;
    int code = -1;
    for (char *line = strtok_r(body, "\n", &rest); line; line = strtok_r(NULL, "\n", &rest)) {
        if (c->role && !strncmp(line, "ACT ", 4)) {
            int ms;
            char *args = line + 4;
            if (c->ticket || !next_number(&args, &c->ticket) || !next_number(&args, &ms) ||
                c->ticket <= 0 || ms < 0 || ms > 100000 || *args) return 1;
            c->due = monotonic_ms() + ms;
        } else {
            code = display(&c->view, line);
            if (code >= 0) break;
        }
    }
    if (!c->ticket || c->due > monotonic_ms() || code >= 0) acknowledge(fd, c);
    if (code >= 0) {
        acknowledge(fd, c);
        acknowledge(fd, c);
    }
    return code;
}

static int run(int fd, int role) {
    Client c = {.role = role, .last_reply = monotonic_ms()};
    c.view.animate = !role && isatty(1);
    /* Новому процессу не подходят пакеты от старого запуска с тем же портом. */
    unsigned random;
    if (getrandom(&random, sizeof random, 0) != sizeof random) return 1;
    c.key = 1 + (int)(random % INT_MAX);
    while (!interrupted) {
        long long now = monotonic_ms();
        if (now - c.last_reply >= SERVER_TIMEOUT) {
            dprintf(2, "Сервер не отвечает. Сеанс закрыт.\n");
            return 1;
        }
        if (c.ticket && now >= c.due) {
            c.done = c.ticket;
            c.ticket = 0;
            acknowledge(fd, &c);
        } else if (now >= c.pulse) acknowledge(fd, &c);
        long long next = c.ticket && c.due < c.pulse ? c.due : c.pulse;
        struct pollfd sock = {.fd = fd, .events = POLLIN};
        if (poll(&sock, 1, (int)(next - now)) < 0 && errno != EINTR) return 1;
        if (sock.revents) {
            char packet[PACKET + 1];
            if (receive_packet(fd, NULL, packet) > 0) {
                int code = handle(fd, &c, packet);
                if (code >= 0) return code;
            }
        }
    }
    char bye[40];
    snprintf(bye, sizeof bye, "BYE %d", c.key);
    send(fd, bye, strlen(bye), 0);
    return 128 + interrupted;
}

int main(int argc, char **argv) {
    int port, role = 0;
    if (signals_init() < 0) { perror("Сигналы"); return 1; }
#ifdef OBSERVER
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "--replay")) {
        int delay = 150;
        if (argc == 4 && (parse_int(argv[3], &delay) || delay < 0 || delay > 5000)) return 1;
        return replay(argv[2], delay);
    }
    if (argc != 3 || port_number(argv[2], 1, &port) < 0) {
        dprintf(2, "Запуск: garden5_view IP ПОРТ | --replay журнал [мс]\n");
        return 1;
    }
#else
    if (argc != 4 || port_number(argv[2], 1, &port) < 0 || parse_int(argv[3], &role) ||
        (role != 1 && role != 2)) {
        dprintf(2, "Запуск: garden5_worker IP ПОРТ 1|2\n");
        return 1;
    }
#endif
    int fd = udp_open(argv[1], port, false);
    if (fd < 0) { perror("Клиент UDP"); return 1; }
    int result = run(fd, role);
    close(fd);
    return result;
}
