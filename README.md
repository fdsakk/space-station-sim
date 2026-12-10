# Stacja kosmiczna: projekt z Informatyki przemysłowej

Symulacja systemu sterowania stacją kosmiczną z 3 portami dokującymi: procesy POSIX,
pamięć dzielona, semafory i kolejki komunikatów, zdalny operator przez UDP z HMAC.
C11 + POSIX, Linux.

## Wymagania

Linux albo WSL2 (kolejki komunikatów POSIX nie działają na macOS).

- Arch: `sudo pacman -S --needed gcc make clang cppcheck openssl ncurses`
- Ubuntu / Debian / WSL2: `sudo apt install build-essential clang-format cppcheck libssl-dev libncurses-dev`

## Budowanie i uruchomienie

Wszystkie polecenia z katalogu głównego repozytorium.

```bash
make                 # buduje programy do build/
./build/station      # uruchamia stację; Ctrl+C zatrzymuje i sprząta
./build/station 0.0.0.0  # to samo, a brama sieciowa przyjmuje pakiety z innych komputerów
tail -f stacja.log   # dziennik zdarzeń (w drugim terminalu)
./build/panel        # panel operatora (w drugim terminalu); Ctrl+C zamyka panel
./build/panel fala   # jedna komenda bez ekranu: awaria <1-3>, napraw <1-3>, statek <typ>, fala, shutdown
./build/operator     # zdalny operator przez UDP (te same komendy); ./build/operator <adres stacji>
```

`make slow` buduje wersję 3 razy wolniejszą, wygodną do oglądania. Powrót do normalnego tempa:
`make clean && make`.

`make` przy pierwszym budowaniu tworzy losowy klucz HMAC `config/klucz` (poza repozytorium).
Zdalny operator na innym komputerze potrzebuje kopii tego pliku.

## Testy i jakość

```bash
make test            # testy jednostkowe i scenariusze
make check           # to samo z sanitizerami + clang-format + cppcheck (przed każdym commitem)
make format          # formatuje kod
make clean-ipc       # usuwa ręcznie obiekty IPC (zwykle niepotrzebne: start stacji sprząta sam)
```

Scenariusze: S0 start i zatrzymanie, S1 zwykły ruch, S2 fala zgłoszeń, S3 awaria i naprawa portu,
S4 zabicie statku, S5 zabicie portu, S6 brak potwierdzenia przydziału, S7 fałszywy pakiet,
S8 zawieszony port, S9 zatrzymanie po fali, S10 zniknięcie statku, S11 zabicie stacji.

## Dokumentacja techniczna

### Jak to działa

Statki przylatują w losowych odstępach (co 3-8 s) i czekają w kolejce na wolny port. Statek
awaryjny ma pierwszeństwo, a zwykły po 30 s czekania jest traktowany jak awaryjny (brak
zagłodzenia). Przy porcie statek dokuje, śluza wyrównuje ciśnienie, statek jest obsługiwany, po
czym oddokowuje i odlatuje. Obsługa i naprawa portu zużywają energię: stacja ma 2 jednostki na 3
porty, więc porty czasem czekają na siebie. Operator wywołuje awarie, naprawy, nowe statki i
zatrzymanie systemu.

### Procesy

`station` uruchamia 3 porty, generator i bramę jako swoje procesy potomne. Statki są dziećmi
generatora. Panel i operator to osobne programy spoza drzewa procesów stacji: panel rozmawia ze
sterownikiem lokalnie, operator przez sieć (przez bramę).

| Proces | Ile | Zadanie |
|---|---|---|
| `station` | 1 | Sterownik: kolejka statków, przydział portów, pośredniczy między statkami a portami, nadzór procesów, tworzy i usuwa IPC |
| `port` | 3 | Wykonuje procedury jednego portu i sam odmierza czas etapów; pobiera i oddaje energię |
| `generator` | 1 | Tworzy statki automatycznie albo na polecenie, najwyżej 8 naraz; zgłasza statki zabite sygnałem |
| `gateway` | 1 | Brama UDP: sprawdza podpis pakietu i przekazuje komendę sterownikowi tą samą drogą co panel |
| `ship` | 0-8 | Statek: zgłasza się, potwierdza przydział, prosi o oddokowanie, odlatuje (kończy proces) |
| `panel`, `operator` | osobne programy | Podgląd stanu i komendy, lokalnie albo przez sieć; ich zamknięcie nie wpływa na stację |

Każdy port jest osobnym procesem, więc jego awaria albo zabicie nie zatrzymuje pozostałych.

### Komunikacja (IPC)

Stan współdzielony leży w pamięci dzielonej, rozmowy idą kolejkami komunikatów.

| Obiekt | Nazwa | Do czego |
|---|---|---|
| Pamięć dzielona | `/ss_state` | Stan portów, statków, kolejki i dziennik zdarzeń |
| Semafor binarny | `/ss_mutex` | Wyłączny dostęp do `/ss_state` (każdy odczyt i zapis) |
| Semafor licznikowy | `/ss_energy` | 2 jednostki energii; porty pobierają je przez `sem_trywait` |
| Kolejka | `/ss_ctrl` | Skrzynka sterownika: od statków, portów, generatora, panelu i bramy |
| Kolejki | `/ss_port0..2`, `/ss_gen` | Polecenia sterownika dla portów i generatora |
| Kolejka | `/ss_ship_<pid>` | Skrzynka statku (tworzy i usuwa ją sam statek) |

Każde pole pamięci dzielonej ma jednego pisarza: kolejkę i statki pisze sterownik, rekord portu
jego port (sterownik tylko rezerwuje port i przejmuje rekord martwego portu). Statki nie dotykają
pamięci dzielonej ani semaforów: zabity statek nie może zostawić zablokowanego semafora.

Wszystkie kolejki przenoszą jedną strukturę `struct msg` (`src/common/protocol.h`): typ
komunikatu, pid nadawcy, pid statku, numer portu, typ statku i jedną dodatkową wartość.

### Przebieg obsługi statku

Statek i port nigdy nie rozmawiają bezpośrednio: każdy komunikat idzie przez sterownik.

1. Statek wysyła `SHIP_HELLO` ze swoim typem, a sterownik dopisuje go do kolejki.
2. Gdy jest wolny port, sterownik rezerwuje go pod mutexem i wysyła statkowi `ASSIGNED`.
3. Statek potwierdza (`SHIP_ACK_ASSIGN`), a sterownik każe portowi dokować (`CMD_DOCK`).
4. Port dokuje (3 s) i zgłasza `EV_DOCKED`; sterownik przekazuje statkowi `DOCKED`.
5. Port wyrównuje ciśnienie w śluzie (2 s), pobiera energię i obsługuje statek (4-10 s), po czym
   zgłasza `EV_SERVICE_DONE`; sterownik przekazuje statkowi `SERVICE_DONE`.
6. Statek prosi o oddokowanie (`SHIP_UNDOCK_REQ`), a sterownik wysyła portowi `CMD_UNDOCK`.
7. Port zamyka śluzę (1 s), oddokowuje (2 s) i zgłasza `EV_UNDOCKED`; sterownik wysyła statkowi
   `DEPART_OK`, a statek kończy proces.

Bez potwierdzenia przydziału w 5 s sterownik anuluje rezerwację (`CMD_CANCEL`), a statek uznaje
za utracony. Przy awarii portu statek dostaje `PORT_FAULT` i wraca na początek kolejki.

### Automaty stanów

- **Port:** wolny -> zarezerwowany -> dokowanie -> zadokowany -> oddokowanie -> wolny; z każdego
  stanu: awaria -> naprawa (5 s, z energią) -> wolny.
- **Śluza** (w stanie zadokowany): zamknięta -> wyrównywanie -> otwarta -> zamykanie -> zamknięta.
- **Obsługa** (przy otwartej śluzie): brak -> czeka na energię -> trwa -> zakończona.
- **Statek:** zgłoszony -> leci do portu -> zadokowany -> oddokowuje -> koniec.

Awaria natychmiast zamyka śluzę i oddaje energię. Polecenie niewykonalne w danym stanie port
odrzuca z wpisem w dzienniku. Automat portu (`port_fsm.c`) i kolejka (`queue.c`) to czyste
funkcje bez IPC, testowane osobno.

Typy statków: wahadłowiec (obsługa 4 s), transportowiec (10 s), awaryjny (6 s, wysoki priorytet).

### Sterownik

Pętla główna czeka na `/ss_ctrl` przez `mq_timedreceive` z limitem 100 ms, a po każdym
komunikacie albo upływie limitu:

1. obsługuje komunikat;
2. zbiera zakończone procesy potomne (`waitpid(WNOHANG)`);
3. sprawdza, czy żyją porty i statki (`kill(pid, 0)`);
4. sprawdza limity czasu potwierdzeń przydziału;
5. przydziela wolne porty statkom z kolejki;
6. publikuje kopię kolejki i rekordów statków w `/ss_state`.

**Start:** blokada pliku `/tmp/ss_station.lock` pozwala działać tylko jednej stacji. Jeśli
blokada jest wolna, sterownik usuwa pozostałości IPC po poprzedniej, zabitej stacji.
**Zatrzymanie** (`shutdown`, `SIGINT`, `SIGTERM`, `SIGHUP`): `SIGTERM` do procesów potomnych,
`waitpid` na każdy, `DEPART_OK` do pozostałych statków, usunięcie wszystkich obiektów IPC.
Procesy potomne dostają `SIGTERM` także wtedy, gdy stacja zginie od `kill -9`
(`prctl(PR_SET_PDEATHSIG)`).

### Współbieżność

| Problem | Rozwiązanie |
|---|---|
| Wyścig danych | Każdy odczyt i zapis `/ss_state` pod mutexem; w sekcji krytycznej tylko kopiowanie danych |
| Podwójny przydział portu | Porty przydziela tylko sterownik; sprawdzenie i rezerwacja w jednej sekcji krytycznej |
| Zakleszczenie mutex + energia | Z mutexem nikt nie czeka; energia przez nieblokujące `sem_trywait`, ponowna próba w następnym cyklu |
| Zakleszczenie na kolejkach | Sterownik wysyła z `O_NONBLOCK`, więc zawsze odbiera swoją kolejkę; nieudane wysłanie do statku = statek utracony |
| Zagłodzenie | Statek czekający ponad 30 s ma priorytet awaryjnego |
| Wyciek energii | Pobranie energii i flaga "trzyma energię" w jednej sekcji krytycznej; za martwy port energię oddaje sterownik |
| Śmierć procesu | Martwy port: sterownik ogłasza awarię, `napraw` uruchamia nowy proces, który przejmuje rekord. Martwy statek: sterownik zwalnia jego port |
| Sygnały | Funkcja obsługi tylko ustawia flagę `volatile sig_atomic_t`, resztę robi pętla główna; na czas `fork` sygnały są zablokowane |

Niezmienniki sprawdzane w testach: port ma najwyżej jeden statek, śluza jest otwarta tylko przy
zadokowanym statku, oddokowanie zaczyna się przy zamkniętej śluzie, porty trzymające energię plus
wolne jednostki to zawsze 2, po zatrzymaniu `/dev/shm` i `/dev/mqueue` są czyste.

### Sieć i bezpieczeństwo

Brama nasłuchuje na UDP, port 5555 (domyślnie tylko `127.0.0.1`). Pakiet ma postać
`<znacznik czasu ms> <komenda> <HMAC-SHA256 hex>`, najwyżej 256 bajtów. Podpis wspólnym kluczem
chroni przed podrobieniem komendy, a znacznik czasu (rosnący, w oknie 30 s) przed powtórzeniem
pakietu. Podpis porównujemy w stałym czasie (`CRYPTO_memcmp`). Brama odpowiada tylko na pakiety
z poprawnym podpisem. Komendy nie są szyfrowane, bo nie są tajne.

### Ograniczenia

- `kill -9` procesu w trakcie sekcji krytycznej zostawia zablokowany mutex (statków to nie dotyczy).
- Zawieszony port nie jest wykrywany; jego nadmiarowe polecenia przepadają z wpisem w dzienniku.
- Generator i brama nie są uruchamiane ponownie po śmierci.
- Jeden zdalny operator naraz; tylko Linux i IPv4.

### Struktura kodu

```
src/common/      wspólne: config.h (wszystkie stałe), protocol (komunikaty), state (pamięć
                 dzielona), ipc, signals, log, commands (parser komend), hmac, timeutil, die
src/station/     main (pętla), control (reakcje na komunikaty), queue (kolejka), supervisor (procesy)
src/port/        main, port_fsm (automat portu, śluzy i obsługi)
src/ship/ src/generator/ src/gateway/ src/panel/ src/operator/
tests/unit/      testy jednostkowe (assert, bez frameworka)
tests/scenarios/ scenariusze S0-S11 jako skrypty powłoki
```

Czasy, limity i nazwy obiektów IPC są w jednym pliku: `src/common/config.h`.
