/* Dziennik zdarzeń: każdy wpis trafia do pliku stacja.log i do bufora w pamięci dzielonej. */
#include "log.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "die.h"
#include "ipc.h"

#define WHO_LEN 16

static char log_who[WHO_LEN];
static struct station_state *log_state;
static sem_t *log_mutex;
static int log_fd = -1;

/* Przygotowuje dziennik w tym procesie: zapamiętuje nazwę procesu, pamięć dzieloną i mutex oraz
 * otwiera plik. Trzeba ją wywołać przed pierwszym log_event. */
void log_init(const char *who, struct station_state *state, sem_t *mutex)
{
    snprintf(log_who, sizeof log_who, "%s", who);
    log_state = state;
    log_mutex = mutex;
    /* O_APPEND: każdy write trafia na koniec pliku, także gdy pisze kilka procesów naraz. */
    log_fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (log_fd == -1) {
        die("open " LOG_PATH);
    }
}

/* Zamyka plik dziennika. Po niej nie wolno już wołać log_event. */
void log_close(void)
{
    if (close(log_fd) == -1) {
        die("close " LOG_PATH);
    }
    log_fd = -1;
}

/* Dopisuje wiersz do bufora cyklicznego.
 * Przebieg:
 * 1. Kopiuje wiersz na miejsce next (za długi zostaje obcięty).
 * 2. Przesuwa next o jeden, a za końcem tablicy wraca na początek. Pełny bufor nadpisuje więc
 *    najstarszy wpis.
 * 3. Zwiększa licznik wpisów, dopóki bufor się nie zapełni. */
void log_ring_push(struct log_ring *ring, const char *line)
{
    snprintf(ring->lines[ring->next], LOG_LINE_LEN, "%s", line);
    ring->next = (ring->next + 1) % LOG_LINES;
    if (ring->count < LOG_LINES) {
        ring->count++;
    }
}

/* Wpisuje do buf bieżący czas lokalny w postaci GG:MM:SS.mmm. */
static void format_time(char *buf, size_t len)
{
    struct timespec now;
    struct tm local;
    if (clock_gettime(CLOCK_REALTIME, &now) == -1 || localtime_r(&now.tv_sec, &local) == NULL) {
        die("czas");
    }
    char hms[16];
    strftime(hms, sizeof hms, "%H:%M:%S", &local);
    snprintf(buf, len, "%s.%03ld", hms, now.tv_nsec / 1000000L);
}

/* Zapisuje jedno zdarzenie w dzienniku; argumenty jak w printf. Nie wolno jej wołać z zajętym
 * mutexem, bo sama go zajmuje i proces zablokowałby sam siebie.
 * Przebieg:
 * 1. Składa wiersz z czasu, nazwy procesu i treści.
 * 2. Pod mutexem kopiuje go do bufora w pamięci dzielonej, z którego czyta panel.
 * 3. Po zwolnieniu mutexu dopisuje go do pliku. */
void log_event(const char *fmt, ...)
{
    char stamp[16];
    format_time(stamp, sizeof stamp);

    /* Wiersz = "czas proces treść". Treść dopisujemy za prefiksem; za długa zostaje obcięta. */
    char line[LOG_LINE_LEN];
    int prefix = snprintf(line, sizeof line, "%s %-9s ", stamp, log_who);
    va_list args;
    va_start(args, fmt);
    vsnprintf(line + prefix, sizeof line - prefix, fmt, args);
    va_end(args);

    /* Sekcja krytyczna tylko na kopię do pamięci dzielonej; zapis do pliku poza nią. */
    ipc_lock(log_mutex);
    log_ring_push(&log_state->log, line);
    ipc_unlock(log_mutex);

    /* Jedno wywołanie write = cały wiersz naraz (wiersze różnych procesów się nie przeplatają). */
    size_t len = strlen(line);
    line[len] = '\n';
    if (write(log_fd, line, len + 1) == -1) {
        perror("write " LOG_PATH);
    }
}
