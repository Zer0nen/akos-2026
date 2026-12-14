#include "garden.h"
#include "net.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Слоты 0 и 1 принадлежат садовникам, остальные отданы наблюдателям.
   key == 0 означает свободный слот. У каждого клиента своя нумерация. */
enum { PEERS = 24 };
typedef struct {
    struct sockaddr_in addr;
    int key, seq;
    long long seen, retry;
    size_t used, sent;  // начало очереди длиной sent ждёт подтверждения
    off_t offset;  // первая ещё не прочитанная строка журнала наблюдателя
    char out[128 * 1024];
    bool overflow;
} Peer;

typedef struct {
    State garden;
    Peer peers[PEERS];
    off_t log_size;
    int route[2][CELLS], cursor[2], ticket[2];  // цель и номер текущего действия
    int worked, log_fd, yielding, yield_cell;
    bool watch, started, dirty, log_error;
    unsigned packets, retries;
} Server;

static void enqueue(Peer *p, const char *line) {
    if (!p->key) return;
    size_t n = strlen(line);
    if (n > sizeof p->out - p->used) {
        p->overflow = true;
        return;
    }
    memcpy(p->out + p->used, line, n);
    p->used += n;
}

/* В полёте одна датаграмма на клиента. При повторе её состав неизменен,
   даже если за это время в конец очереди добавились новые события. */
static void flush(Server *s, int fd, Peer *p, long long now) {
    if (!p->key || now < p->retry) return;
    /* Медленный наблюдатель дочитывает общий журнал по своему смещению.
       В памяти остаётся только текущий пакет из целых строк. */
    if (p >= s->peers + 2 && !p->used && p->offset < s->log_size) {
        ssize_t n = pread(s->log_fd, p->out, PACKET - 32, p->offset);
        while (n > 0 && p->out[n - 1] != '\n') --n;
        if (n <= 0) { s->log_error = true; return; }
        p->used = (size_t)n;
        p->offset += n;
    }
    if (!p->used) return;
    char packet[PACKET];
    int header = snprintf(packet, sizeof packet, "%d %d\n", p->key, p->seq);
    if (p->sent) ++s->retries;
    else {
        size_t room = sizeof packet - (size_t)header;
        p->sent = p->used < room ? p->used : room;
        while (p->sent && p->out[p->sent - 1] != '\n') --p->sent;
    }
    memcpy(packet + header, p->out, p->sent);
    sendto(fd, packet, header + p->sent, 0, (struct sockaddr *)&p->addr, sizeof p->addr);
    ++s->packets;
    p->retry = now + RETRY_MS;
}

/* Журнал хранит ровно те строки, из которых наблюдатель собирает экран. */
static void broadcast(Server *s, const char *line) {
    if (!s->watch) return;
    int n = dprintf(s->log_fd, "%s", line);
    if (n < 0) s->log_error = true;
    else s->log_size += n;
}

static void event(Server *s, int id, const char *format, ...) {
    char text[200], line[256];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    snprintf(line, sizeof line, "INFO Садовник %d: %s.\n", id + 1, text);
    enqueue(&s->peers[id], line);
    broadcast(s, line);
    s->dirty = true;
}

static void publish_view(Server *s) {
    const State *g = &s->garden;
    const Actor *a = g->actors;
    int status[2];
    for (int i = 0; i < 2; ++i)
        status[i] = !s->peers[i].key && a[i].status != FINISHED ? OFFLINE : a[i].status;
    char line[LINE_CAP];
    snprintf(line, sizeof line, "VIEW %d %d %d %d %d %d %d %d %.*s\n",
             g->cfg.rows, g->cfg.cols, s->worked, g->reachable_count,
             a[0].position, status[0], a[1].position, status[1],
             g->cfg.rows * g->cfg.cols, g->cells);
    broadcast(s, line);
    s->dirty = false;
}

static void drop(Server *s, int id) {
    s->peers[id].key = 0;
    s->peers[id].used = 0;
    if (id >= 2) return;
    Actor *a = &s->garden.actors[id];
    /* Сбрасывается только незавершённое действие. Позиция и курсор остаются. */
    if (a->status != FINISHED) {
        s->yielding = -1;
        a->destination = -1;
        a->status = READY;
        event(s, id, "отключился, прогресс сохранён");
    }
}

static void finish_actor(Actor *a) {
    a->status = FINISHED;
    a->position = a->destination = -1;
}

static void start_action(Server *s, int id, int next) {
    State *g = &s->garden;
    Actor *a = &g->actors[id];
    int cols = g->cfg.cols;
    bool work = a->position == next;
    a->status = work ? PROCESSING : MOVING;
    if (work) event(s, id, "начал обработку (%d,%d)", next / cols, next % cols);
    else {
        a->destination = next;
        event(s, id, "начал переход (%d,%d) -> (%d,%d)",
              a->position / cols, a->position % cols, next / cols, next % cols);
    }
    s->ticket[id] = s->ticket[id] == INT_MAX ? 1 : s->ticket[id] + 1;
    int ms = (work ? g->cfg.work : g->cfg.move[id]) * g->cfg.unit_ms;
    char line[64];
    snprintf(line, sizeof line, "ACT %d %d\n", s->ticket[id], ms);
    enqueue(&s->peers[id], line);
}

static void advance(Server *s, int id) {
    State *g = &s->garden;
    Actor *a = &g->actors[id];
    int cols = g->cfg.cols, count = g->cfg.rows * cols;
    if (!s->peers[id].key || (a->status != READY && a->status != WAITING)) return;
    int *cursor = &s->cursor[id], previous = *cursor;
    while (*cursor < count) {
        int cell = s->route[id][*cursor];
        if (g->cells[cell] == '#')
            event(s, id, "пропустил (%d,%d): препятствие", cell / cols, cell % cols);
        else if (g->cells[cell] != '+' && g->reachable[id][cell])
            break;
        ++*cursor;
    }
    if (*cursor == count) {
        finish_actor(a);
        event(s, id, "закончил маршрут и освободил клетку");
        return;
    }
    int target = s->route[id][*cursor];
    int next = a->position == target ? target : next_step(g, id, target);
    if (next < 0) {
        if (a->status != WAITING || previous != *cursor)
            event(s, id, "ожидает путь к (%d,%d)", target / cols, target % cols);
        a->status = WAITING;
        return;
    }
    start_action(s, id, next);
}

static void complete(Server *s, int id) {
    State *g = &s->garden;
    Actor *a = &g->actors[id];
    int cols = g->cfg.cols;
    if (a->status == PROCESSING) {
        g->cells[a->position] = '+';
        ++a->processed;
        ++s->worked;
        ++s->cursor[id];
        if (s->yielding == 1 - id) s->yielding = -1;
        event(s, id, "закончил обработку (%d,%d)", a->position / cols, a->position % cols);
    } else {
        a->position = a->destination;
        a->destination = -1;
        event(s, id, "закончил переход в (%d,%d)", a->position / cols, a->position % cols);
    }
    a->status = READY;
}

/* Уступающий ждёт в стороне, пока второй не закончит обработку своей цели. */
static int continue_yield(Server *s) {
    int id = s->yielding;
    const Actor *a = &s->garden.actors[id];
    if (a->status == MOVING) return -1;
    if (a->position == s->yield_cell) {
        advance(s, 1 - id);
    } else {
        int step = next_step(&s->garden, id, s->yield_cell);
        if (step < 0) return 2;
        start_action(s, id, step);
    }
    return -1;
}

/* Возвращает -1, пока есть действие или ожидается переподключение. */
static int schedule(Server *s) {
    if (!s->started) {
        if (!s->peers[0].key || !s->peers[1].key) return -1;
        s->started = true;
    }
    if (s->worked == s->garden.reachable_count) return 0;
    if (s->yielding >= 0) return continue_yield(s);
    for (int id = 0; id < 2; ++id) advance(s, id);
    /* Если второй освободил клетку, первый может выйти из ожидания сразу. */
    if (s->garden.actors[0].status == WAITING && s->garden.actors[1].status == FINISHED) advance(s, 0);
    for (int id = 0; id < 2; ++id) {
        Status status = s->garden.actors[id].status;
        if (status != FINISHED && (!s->peers[id].key || status != WAITING)) return -1;
    }
    const State *g = &s->garden;
    if (g->cfg.detours && g->actors[0].status == WAITING && g->actors[1].status == WAITING) {
        for (int id = 0; id < 2; ++id) {
            int other = 1 - id;
            int cell = find_yield_cell(g, id, s->route[other][s->cursor[other]]);
            if (cell < 0) continue;
            s->yielding = id;
            s->yield_cell = cell;
            event(s, id, "уступает дорогу садовнику %d, отходит в (%d,%d)",
                  other + 1, cell / g->cfg.cols, cell % g->cfg.cols);
            return continue_yield(s);
        }
    }
    return 2;
}

static void reply(int fd, const struct sockaddr_in *addr, int key, const char *text) {
    char buf[256];
    int n = snprintf(buf, sizeof buf, "%d 0\n%s", key, text);
    sendto(fd, buf, (size_t)n, 0, (const struct sockaddr *)addr, sizeof *addr);
}

static void join(Server *s, int fd, struct sockaddr_in addr, int key, int role) {
    int i = role ? role - 1 : 2;
    if (!role && !s->watch) {
        reply(fd, &addr, key, "ERR Наблюдение выключено в режиме basic.");
        return;
    }
    if (!role) while (i < PEERS && s->peers[i].key) ++i;
    if (i == PEERS || s->peers[i].key) {
        reply(fd, &addr, key, role ? "ERR Этот садовник уже подключён." : "ERR Нет мест.");
        return;
    }
    Peer *p = &s->peers[i];
    memset(p, 0, sizeof *p);
    p->key = key;
    p->addr = addr;
    p->seq = 1;
    p->seen = monotonic_ms();
    if (!role) {
        p->offset = s->log_size;
        s->dirty = true;
    }
    else if (s->garden.actors[i].status == FINISHED) event(s, i, "маршрут уже закончен, ждёт итога");
    else if (s->started) event(s, i, "переподключился и продолжает с сохранённой позиции");
    else event(s, i, "подключился, работа начнётся после подключения обоих");
}

/* ACK подтверждает пакет, done — последнее действие, действительно
   выполненное клиентом. При потере ACK оба номера повторятся в пульсе. */
static void receive(Server *s, int fd, bool closing) {
    char msg[PACKET + 1], *rest;
    struct sockaddr_in addr;
    if (receive_packet(fd, &addr, msg) <= 0) return;
    char *type = strtok_r(msg, " ", &rest);
    int key, seq, done;
    if (!type || !next_number(&rest, &key) || key <= 0) return;
    int i = 0;
    for (; i < PEERS; ++i) {
        Peer *p = &s->peers[i];
        if (p->key == key && p->addr.sin_port == addr.sin_port &&
            p->addr.sin_addr.s_addr == addr.sin_addr.s_addr) break;
    }
    if (i == PEERS) {
        int role;
        if (!closing && !strcmp(type, "HELLO") && next_number(&rest, &role) &&
            role >= 0 && role <= 2 && !strtok_r(NULL, " ", &rest)) join(s, fd, addr, key, role);
        return;
    }
    if (!strcmp(type, "BYE") && !*rest) {
        if (closing) s->peers[i].key = 0;
        else drop(s, i);
        return;
    }
    Peer *p = &s->peers[i];
    if (strcmp(type, "ACK") || !next_number(&rest, &seq) || !next_number(&rest, &done) ||
        strtok_r(NULL, " ", &rest) || seq < p->seq - 1 || seq > p->seq || done < 0) return;
    /* В конце сеанса повтор старого ACK не означает, что очередь продвинулась. */
    bool advanced = seq == p->seq && p->sent;
    if (!closing || advanced) p->seen = monotonic_ms();
    if (advanced) {
        p->used -= p->sent;
        memmove(p->out, p->out + p->sent, p->used);
        p->sent = p->retry = 0;
        ++p->seq;
    }
    if (!closing && i < 2 && done && done == s->ticket[i]) {
        Status state = s->garden.actors[i].status;
        if (state == MOVING || state == PROCESSING) complete(s, i);
    }
    if (!p->used && !closing && (i < 2 || p->offset == s->log_size)) reply(fd, &addr, key, "");
}

static int serve(Server *s, int fd) {
    while (!interrupted) {
        struct pollfd sock = {.fd = fd, .events = POLLIN};
        if (poll(&sock, 1, 25) < 0 && errno != EINTR) return 1;
        if (interrupted) break;
        if (sock.revents & POLLIN) receive(s, fd, false);
        long long now = monotonic_ms();
        for (int i = 0; i < PEERS; ++i) {
            Peer *p = &s->peers[i];
            if (p->key && (p->overflow || now - p->seen >= PEER_TIMEOUT)) drop(s, i);
        }
        int result = schedule(s);
        if (s->log_error) return 1;
        if (result >= 0) return result;
        if (s->dirty) publish_view(s);
        for (int i = 0; i < PEERS; ++i) flush(s, fd, &s->peers[i], now);
    }
    return 128 + interrupted;
}

static int finish(Server *s, int fd, int result) {
    State *g = &s->garden;
    int cols = g->cfg.cols, count = g->cfg.rows * cols;
    for (int id = 0; id < 2; ++id) finish_actor(&g->actors[id]);
    publish_view(s);
    char left[CELLS + 1], line[LINE_CAP];
    for (int i = 0; i < count; ++i)
        left[i] = g->cells[i] != '.' ? '-' : g->reachable[0][i] || g->reachable[1][i] ? 'r' : 'u';
    left[count] = 0;
    snprintf(line, sizeof line, "LEFT %d %d %s\n", g->cfg.rows, cols, left);
    broadcast(s, line);
    for (int id = 0; id < 2; ++id) {
        char own[CELLS + 1];
        for (int i = 0; i < count; ++i)
            own[i] = left[i] == 'r' && !g->reachable[id][i] ? '-' : left[i];
        own[count] = 0;
        snprintf(line, sizeof line, "LEFT %d %d %s\n", g->cfg.rows, cols, own);
        enqueue(&s->peers[id], line);
    }
    snprintf(line, sizeof line, "INFO Итог: обработано %d из %d достижимых клеток. По садовникам: %d и %d.\n",
             s->worked, g->reachable_count, g->actors[0].processed, g->actors[1].processed);
    broadcast(s, line);
    if (s->log_error) { perror("Запись журнала"); result = 1; }
    snprintf(line, sizeof line, "END %d\n", result);
    broadcast(s, line);
    for (int i = 0; i < 2; ++i) enqueue(&s->peers[i], line);

    /* Очереди больше не растут. Даём каждому клиенту время на очередной
       пакет, даже если на чтение всего журнала уйдёт несколько секунд. */
    long long start = monotonic_ms();
    for (int i = 0; i < PEERS; ++i) s->peers[i].seen = start;
    int missed = 0;
    do {
        bool pending = false;
        long long now = monotonic_ms();
        for (int i = 0; i < PEERS; ++i) {
            Peer *p = &s->peers[i];
            if (!p->key || (!p->used && (i < 2 || p->offset == s->log_size))) continue;
            if (now - p->seen >= FINISH_IDLE_MS) {
                ++missed;
                p->key = 0;
                continue;
            }
            flush(s, fd, p, now);
            pending = true;
        }
        if (!pending) break;
        struct pollfd sock = {.fd = fd, .events = POLLIN};
        if (poll(&sock, 1, 25) > 0) receive(s, fd, true);
    } while (true);
    dprintf(1, "UDP: отправлено %u пакетов данных, повторов %u, без подтверждения %d.\n",
            s->packets, s->retries, missed);
    return result;
}

int main(int argc, char **argv) {
    static Server s = {.log_fd = -1, .yielding = -1};
    int port;
    if (argc < 4 || argc > 5 || port_number(argv[2], 0, &port) < 0 ||
        (strcmp(argv[3], "basic") && strcmp(argv[3], "watch"))) {
        fprintf(stderr, "Запуск: garden5_server IP ПОРТ basic|watch [карта]\n");
        return 1;
    }
    s.watch = !strcmp(argv[3], "watch");
    if (load_garden(&s.garden, argc == 5 ? argv[4] : "data/demo.txt") < 0) return 1;
    for (int id = 0; id < 2; ++id) make_route(&s.garden, id, s.route[id]);
    if (signals_init() < 0) { perror("Сигналы"); return 1; }
    int listener = udp_open(argv[1], port, true);
    if (listener < 0) { perror("Сервер UDP"); return 1; }
    struct sockaddr_in address;
    socklen_t length = sizeof address;
    if (getsockname(listener, (struct sockaddr *)&address, &length) < 0) {
        perror("Порт сервера");
        close(listener);
        return 1;
    }
    if (s.watch) {
        s.log_fd = open("garden.log", O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (s.log_fd < 0) { perror("Журнал"); close(listener); return 1; }
    }
    int result = dprintf(STDOUT_FILENO, "READY %s %u (%s)\n", argv[1], (unsigned)ntohs(address.sin_port), argv[3]) < 0
                 ? 1 : serve(&s, listener);
    result = finish(&s, listener, result);
    close(listener);
    if (s.log_fd >= 0) {
        close(s.log_fd);
        puts("Журнал: garden.log");
    }
    printf("Завершение сеанса: %s.\n", end_reason(result));
    return result;
}
