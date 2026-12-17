/* Nadzór nad procesami potomnymi stacji: uruchamianie (fork + exec), zbieranie, zatrzymanie. */
#include "supervisor.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../common/config.h"
#include "../common/die.h"
#include "../common/log.h"
#include "../common/signals.h"

#define CHILD_NAME_LEN 24

struct child {
    pid_t pid; /* 0 = wolne miejsce */
    int port;  /* indeks portu, gdy to proces portu; -1 = inny proces */
    char name[CHILD_NAME_LEN];
};

static struct child children[CHILD_COUNT];

/* Szuka w tablicy children wpisu o podanym pid. Wywołana z pid 0 znajduje wolne miejsce. Zwraca
 * NULL, gdy takiego wpisu nie ma. */
static struct child *find_child(pid_t pid)
{
    for (int i = 0; i < CHILD_COUNT; i++) {
        if (children[i].pid == pid) {
            return &children[i];
        }
    }
    return NULL;
}

/* Tworzy proces potomny stacji i zamienia go w podany program z jednym argumentem (arg może być
 * NULL). Zwraca wpis dziecka w tablicy children.
 * Przebieg:
 * 1. Szuka wolnego miejsca w tablicy; jego brak to błąd, który kończy stację.
 * 2. Składa ścieżkę programu, np. ./build/port.
 * 3. Wywołuje signals_fork: od tej chwili działają dwa procesy, rodzic i dziecko.
 * 4. Dziecko przez execl zastępuje swój kod programem. Dalsze linie wykona tylko wtedy, gdy execl
 *    się nie uda: wypisze błąd i się zakończy.
 * 5. Rodzic zapisuje pid i nazwę dziecka w tablicy oraz wpis w dzienniku. */
static struct child *spawn(const char *program, const char *arg)
{
    struct child *slot = find_child(0);
    if (slot == NULL) {
        fprintf(stderr, "supervisor: brak miejsca na proces %s\n", program);
        exit(EXIT_FAILURE);
    }
    char path[PATH_LEN];
    snprintf(path, sizeof path, "%s/%s", BIN_DIR, program);

    pid_t pid = signals_fork();
    if (pid == -1) {
        die("fork");
    }
    if (pid == 0) {
        /* Proces potomny: zastępujemy go programem. Gdy arg == NULL, lista kończy się wcześniej. */
        execl(path, program, arg, (char *)NULL);
        perror(path);
        _exit(EXIT_FAILURE);
    }
    slot->pid = pid;
    snprintf(slot->name, sizeof slot->name, "%s%s%s", program, arg ? " " : "", arg ? arg : "");
    log_event("uruchomiono %s (pid %d)", slot->name, (int)pid);
    return slot;
}

/* Uruchamia proces, który nie jest portem (generator albo bramę). Wartość port = -1 odróżnia go w
 * tablicy children od procesów portów. */
void supervisor_spawn(const char *program, const char *arg)
{
    spawn(program, arg)->port = -1;
}

/* Uruchamia proces portu o podanym indeksie (od 0). Wołana przy starcie stacji i przy naprawie
 * portu, którego proces zginął.
 * Przebieg:
 * 1. Zamienia indeks na numer od 1 zapisany jako tekst, bo argument programu jest napisem.
 * 2. Uruchamia program port z tym numerem.
 * 3. Zapisuje indeks portu we wpisie dziecka, żeby supervisor_port_running umiał je znaleźć. */
void supervisor_spawn_port(int port)
{
    char arg[NAME_LEN];
    snprintf(arg, sizeof arg, "%d", port + 1); /* numer dla ludzi */
    spawn("port", arg)->port = port;
}

/* Sprawdza, czy w tablicy children jest działający proces portu o podanym indeksie. Zwraca 1, gdy
 * jest, a 0, gdy proces się zakończył i został już zebrany. */
int supervisor_port_running(int port)
{
    for (int i = 0; i < CHILD_COUNT; i++) {
        if (children[i].pid != 0 && children[i].port == port) {
            return 1;
        }
    }
    return 0;
}

/* Zapisuje w dzienniku, jak zakończył się proces: zabity sygnałem (z numerem sygnału) czy
 * zakończony samodzielnie (z kodem wyjścia). Oba przypadki rozróżnia na podstawie status z
 * waitpid. */
static void log_exit(const struct child *c, int status)
{
    if (WIFSIGNALED(status)) {
        log_event("%s (pid %d) zabity sygnałem %d", c->name, (int)c->pid, WTERMSIG(status));
    } else {
        log_event("%s (pid %d) zakończył się, kod %d", c->name, (int)c->pid, WEXITSTATUS(status));
    }
}

/* Zbiera procesy potomne, które już się zakończyły, żeby nie zostały procesami zombie. Wołana w
 * każdym cyklu pętli głównej.
 * Przebieg:
 * 1. Pyta system o dowolne zakończone dziecko i powtarza to, aż nie ma kolejnych.
 * 2. Dla każdego zapisuje w dzienniku sposób zakończenia i zwalnia wpis w tablicy. Po tym
 *    zwolnieniu sterownik widzi, że proces portu nie działa.
 * 3. ECHILD oznacza brak dzieci i nie jest błędem; każdy inny błąd kończy stację. */
void supervisor_reap(void)
{
    int status;
    pid_t pid;
    /* WNOHANG: zbieramy tylko procesy już zakończone, bez czekania. */
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        struct child *c = find_child(pid);
        if (c != NULL) {
            log_exit(c, status);
            c->pid = 0;
        }
    }
    if (pid == -1 && errno != ECHILD) {
        die("waitpid");
    }
}

/* Zatrzymuje wszystkie procesy potomne przy zamykaniu stacji.
 * Przebieg:
 * 1. Wysyła SIGTERM do każdego działającego dziecka. ESRCH (procesu już nie ma) nie jest błędem.
 * 2. Dopiero potem czeka po kolei na zakończenie każdego, więc dzieci zamykają się równocześnie.
 *    EINTR oznacza, że czekanie przerwał sygnał, i trzeba je ponowić.
 * 3. Zapisuje sposób zakończenia w dzienniku i zwalnia wpis. */
void supervisor_stop_all(void)
{
    for (int i = 0; i < CHILD_COUNT; i++) {
        if (children[i].pid != 0 && kill(children[i].pid, SIGTERM) == -1 && errno != ESRCH) {
            die("kill");
        }
    }
    for (int i = 0; i < CHILD_COUNT; i++) {
        if (children[i].pid == 0) {
            continue;
        }
        int status;
        while (waitpid(children[i].pid, &status, 0) == -1) {
            if (errno != EINTR) {
                die("waitpid");
            }
        }
        log_exit(&children[i], status);
        children[i].pid = 0;
    }
}
