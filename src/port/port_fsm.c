/* Automat portu dokującego razem ze śluzą i obsługą.
 * Czyste funkcje bez IPC: wejście (rekord, polecenie albo upływ czasu) -> nowy rekord i akcje. */
#include "port_fsm.h"

#include "../common/config.h"

/* Zwraca pustą akcję: proces portu nie ma nic do zrobienia. */
static struct port_action no_action(void)
{
    struct port_action a = {0};
    return a;
}

/* Zwraca akcję "wyślij do sterownika zdarzenie o podanym typie, dotyczące podanego statku". */
static struct port_action event(enum msg_type type, pid_t ship)
{
    struct port_action a = no_action();
    a.send = 1;
    a.event = type;
    a.ship = ship;
    return a;
}

/* Zwraca akcję "polecenie odrzucone", z jego typem i statkiem do wpisu w dzienniku. Rekordu portu
 * nie zmienia. */
static struct port_action reject(const struct msg *cmd)
{
    struct port_action a = no_action();
    a.ship = cmd->ship;
    a.rejected = 1;
    a.rejected_type = (enum msg_type)cmd->type;
    return a;
}

/* Jeśli port trzyma energię, zdejmuje flagę has_energy i dopisuje do akcji zlecenie oddania
 * jednostki. Gdy energii nie trzyma, nic nie robi.
 * Flaga "trzyma energię" i sem_post muszą zmienić się w tej samej sekcji krytycznej (liczba portów
 * z flagą + wolne jednostki = wszystkie jednostki), więc automat tylko zleca oddanie energii. */
static void drop_energy(struct port_record *p, struct port_action *a)
{
    if (p->has_energy) {
        p->has_energy = 0;
        a->release_energy = 1;
    }
}

/* Zwraca czas obsługi w ms dla podanego typu statku. Ostatni return dotyczy tylko wartości spoza
 * enum. */
static long long service_ms(enum ship_type type)
{
    switch (type) {
    case SHIP_TYPE_SHUTTLE:
        return SERVICE_SHUTTLE_MS;
    case SHIP_TYPE_FREIGHTER:
        return SERVICE_FREIGHTER_MS;
    case SHIP_TYPE_EMERGENCY:
        return SERVICE_EMERGENCY_MS;
    }
    return SERVICE_FREIGHTER_MS;
}

/* Rezerwuje port dla statku: zapisuje stan, pid i typ. Woła ją sterownik, nie proces portu. */
void port_fsm_reserve(struct port_record *p, pid_t ship, enum ship_type type)
{
    p->state = PORT_RESERVED;
    p->ship = ship;
    p->ship_type = type;
}

/* Wykonuje CMD_DOCK: ZAREZERWOWANY -> DOKOWANIE i ustawia koniec dokowania. Odrzuca polecenie, gdy
 * port nie jest zarezerwowany albo polecenie dotyczy innego statku. */
static struct port_action dock(struct port_record *p, const struct msg *cmd, long long now_ms)
{
    if (p->state != PORT_RESERVED || cmd->ship != p->ship) {
        return reject(cmd);
    }
    p->state = PORT_DOCKING;
    p->timer_end_ms = now_ms + DOCK_MS;
    return no_action();
}

/* Wykonuje CMD_CANCEL: ZAREZERWOWANY -> WOLNY, gdy statek nie potwierdził przydziału albo zginął
 * przed dokowaniem. */
static struct port_action cancel(struct port_record *p, const struct msg *cmd)
{
    /* Jak w dock: anulowanie dla innego statku (spóźnione) nie zabiera cudzej rezerwacji. */
    if (p->state != PORT_RESERVED || cmd->ship != p->ship) {
        return reject(cmd);
    }
    p->state = PORT_FREE;
    p->ship = 0;
    return no_action();
}

/* Wykonuje CMD_UNDOCK: DOKOWANIE albo ZADOKOWANY -> ODDOKOWANIE.
 * Oddokowanie na prośbę statku albo po jego utracie, także w trakcie dokowania lub obsługi:
 * najpierw stan bezpieczny (obsługa przerwana, energia oddana, śluza zamknięta). */
static struct port_action undock(struct port_record *p, const struct msg *cmd, long long now_ms)
{
    if (p->state != PORT_DOCKING && p->state != PORT_DOCKED) {
        return reject(cmd);
    }
    struct port_action a = no_action();
    drop_energy(p, &a);
    p->service = SERVICE_NONE;
    p->lock = LOCK_CLOSED;
    p->state = PORT_UNDOCKING;
    p->timer_end_ms = now_ms + UNDOCK_MS;
    return a;
}

/* Wykonuje CMD_FAULT: z każdego stanu poza AWARIA przechodzi do AWARIA. Zwraca zdarzenie EV_FAULT
 * z pid statku, który był w porcie (0, gdy port był pusty). Zdarzenie tworzy przed wyzerowaniem
 * p->ship, bo potem pid byłby stracony. */
static struct port_action fault(struct port_record *p, const struct msg *cmd)
{
    if (p->state == PORT_BROKEN) {
        return reject(cmd);
    }
    /* Awaria opróżnia port: stan bezpieczny, a statek wraca do kolejki sterownika. */
    struct port_action a = event(EV_FAULT, p->ship);
    drop_energy(p, &a);
    p->service = SERVICE_NONE;
    p->lock = LOCK_CLOSED;
    p->ship = 0;
    p->state = PORT_BROKEN;
    return a;
}

/* Wykonuje CMD_REPAIR: AWARIA -> NAPRAWA. Czas naprawy zacznie się liczyć dopiero po otrzymaniu
 * energii. */
static struct port_action repair(struct port_record *p, const struct msg *cmd)
{
    if (p->state != PORT_BROKEN) {
        return reject(cmd);
    }
    p->state = PORT_REPAIRING; /* najpierw czeka na energię (port_fsm_needs_energy) */
    return no_action();
}

/* Rozdziela polecenia sterownika do funkcji powyżej i zwraca ich akcję. */
struct port_action port_fsm_command(struct port_record *p, const struct msg *cmd, long long now_ms)
{
    switch (cmd->type) {
    case CMD_DOCK:
        return dock(p, cmd, now_ms);
    case CMD_UNDOCK:
        return undock(p, cmd, now_ms);
    case CMD_FAULT:
        return fault(p, cmd);
    case CMD_REPAIR:
        return repair(p, cmd);
    case CMD_CANCEL:
        return cancel(p, cmd);
    default:
        /* Komunikat, który nie jest poleceniem dla portu. */
        return reject(cmd);
    }
}

/* Prowadzi podrzędne automaty stanu ZADOKOWANY: śluzę i obsługę. W jednym wywołaniu wykonuje
 * najwyżej jedno przejście.
 * Przebieg kolejnych etapów:
 * 1. Śluza zamknięta, obsługa nierozpoczęta: zaczyna wyrównywanie ciśnienia.
 * 2. Minął czas wyrównywania: śluza się otwiera, a obsługa czeka na energię. Pobranie energii i
 *    start obsługi są w port_fsm_energy_taken.
 * 3. Minął czas obsługi: oddaje energię i zaczyna zamykać śluzę.
 * 4. Minął czas zamykania: śluza jest zamknięta, a sterownik dostaje EV_SERVICE_DONE. */
static struct port_action docked_tick(struct port_record *p, long long now_ms)
{
    if (p->lock == LOCK_CLOSED && p->service == SERVICE_NONE) {
        p->lock = LOCK_EQUALIZING;
        p->timer_end_ms = now_ms + EQUALIZE_MS;
    } else if (p->lock == LOCK_EQUALIZING && now_ms >= p->timer_end_ms) {
        p->lock = LOCK_OPEN;
        p->service = SERVICE_WAITING_ENERGY;
    } else if (p->service == SERVICE_RUNNING && now_ms >= p->timer_end_ms) {
        struct port_action a = no_action();
        drop_energy(p, &a);
        p->service = SERVICE_FINISHED;
        p->lock = LOCK_CLOSING;
        p->timer_end_ms = now_ms + LOCK_CLOSE_MS;
        return a;
    } else if (p->lock == LOCK_CLOSING && now_ms >= p->timer_end_ms) {
        /* Zgłaszamy koniec obsługi dopiero przy zamkniętej śluzie: wtedy statek może prosić
         * o oddokowanie, a oddokowanie wymaga zamkniętej śluzy. */
        p->lock = LOCK_CLOSED;
        return event(EV_SERVICE_DONE, p->ship);
    }
    return no_action();
}

/* Kończy naprawę: gdy port ma energię i minął czas naprawy, oddaje energię i przechodzi NAPRAWA ->
 * WOLNY. Wcześniej nic nie robi. */
static struct port_action repairing_tick(struct port_record *p, long long now_ms)
{
    if (!p->has_energy || now_ms < p->timer_end_ms) {
        return no_action();
    }
    struct port_action a = no_action();
    drop_energy(p, &a);
    p->state = PORT_FREE;
    return a;
}

/* Sprawdza, czy minął czas bieżącego etapu, i jeśli tak, wykonuje przejście.
 * Przebieg zależnie od stanu:
 * 1. WOLNY, ZAREZERWOWANY, AWARIA: nic, te stany zmienia tylko polecenie albo rezerwacja.
 * 2. DOKOWANIE: po czasie przechodzi do ZADOKOWANY i zgłasza EV_DOCKED.
 * 3. ZADOKOWANY: oddaje sterowanie automatom śluzy i obsługi (docked_tick).
 * 4. ODDOKOWANIE: po czasie zwalnia port i zgłasza EV_UNDOCKED.
 * 5. NAPRAWA: po czasie zwalnia port (repairing_tick). */
struct port_action port_fsm_tick(struct port_record *p, long long now_ms)
{
    switch (p->state) {
    case PORT_FREE:
    case PORT_RESERVED:
    case PORT_BROKEN:
        return no_action();
    case PORT_DOCKING:
        if (now_ms < p->timer_end_ms) {
            return no_action();
        }
        p->state = PORT_DOCKED;
        return event(EV_DOCKED, p->ship);
    case PORT_DOCKED:
        return docked_tick(p, now_ms);
    case PORT_UNDOCKING: {
        if (now_ms < p->timer_end_ms) {
            return no_action();
        }
        struct port_action a = event(EV_UNDOCKED, p->ship);
        p->state = PORT_FREE;
        p->ship = 0;
        return a;
    }
    case PORT_REPAIRING:
        return repairing_tick(p, now_ms);
    }
    return no_action();
}

/* Mówi, czy port ma teraz próbować pobrać energię: zadokowany statek czeka na obsługę albo naprawa
 * jeszcze nie dostała energii. */
int port_fsm_needs_energy(const struct port_record *p)
{
    return (p->state == PORT_DOCKED && p->service == SERVICE_WAITING_ENERGY) ||
           (p->state == PORT_REPAIRING && !p->has_energy);
}

/* Zapisuje, że port trzyma energię, i zaczyna odliczać czas pracy, która na nią czekała: naprawy
 * albo obsługi (jej czas zależy od typu statku). */
void port_fsm_energy_taken(struct port_record *p, long long now_ms)
{
    p->has_energy = 1;
    if (p->state == PORT_REPAIRING) {
        p->timer_end_ms = now_ms + REPAIR_MS;
    } else {
        p->service = SERVICE_RUNNING;
        p->timer_end_ms = now_ms + service_ms(p->ship_type);
    }
}

/* Zwraca nazwę stanu portu do dziennika i panelu. */
const char *port_state_name(enum port_state state)
{
    switch (state) {
    case PORT_FREE:
        return "WOLNY";
    case PORT_RESERVED:
        return "ZAREZERWOWANY";
    case PORT_DOCKING:
        return "DOKOWANIE";
    case PORT_DOCKED:
        return "ZADOKOWANY";
    case PORT_UNDOCKING:
        return "ODDOKOWANIE";
    case PORT_BROKEN:
        return "AWARIA";
    case PORT_REPAIRING:
        return "NAPRAWA";
    }
    return "NIEZNANY";
}

/* Zwraca nazwę stanu śluzy do dziennika i panelu. */
const char *lock_state_name(enum lock_state state)
{
    switch (state) {
    case LOCK_CLOSED:
        return "ZAMKNIETA";
    case LOCK_EQUALIZING:
        return "WYROWNYWANIE";
    case LOCK_OPEN:
        return "OTWARTA";
    case LOCK_CLOSING:
        return "ZAMYKANIE";
    }
    return "NIEZNANY";
}

/* Zwraca nazwę stanu obsługi do dziennika i panelu. */
const char *service_state_name(enum service_state state)
{
    switch (state) {
    case SERVICE_NONE:
        return "BRAK";
    case SERVICE_WAITING_ENERGY:
        return "CZEKA_NA_ENERGIE";
    case SERVICE_RUNNING:
        return "TRWA";
    case SERVICE_FINISHED:
        return "ZAKONCZONA";
    }
    return "NIEZNANY";
}
