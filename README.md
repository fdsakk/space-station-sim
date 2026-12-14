# Symulator stacji kosmicznej

**Skład grupy:** Jakub Frątczak (56186), Oliwia Setna

## 1. Opis problemu

Stacja ma 3 porty dokujące i tylko 2 jednostki energii. Statki (osobne procesy) przylatują losowo, zgłaszają się do sterownika i czekają w kolejce na port. Statki awaryjne mają pierwszeństwo, a zwykły statek czekający ponad 30 s jest traktowany jak awaryjny. Po przydziale statek dokuje, śluza wyrównuje ciśnienie i się otwiera, port obsługuje statek (z energią), śluza się zamyka, statek oddokowuje i odlatuje.

Operator (lokalnie z panelu albo zdalnie przez UDP) może zepsuć i naprawić port, dodać statek, wywołać falę zgłoszeń i zatrzymać system. System radzi sobie też z nagłym zakończeniem procesu statku albo portu.

## 2. Aktorzy (komunikaty)

| Aktor | Komunikaty / wartości |
|---|---|
| Statek (proces) | zgłoszenie `{wahadłowiec, transportowiec, awaryjny}`, potwierdzenie przydziału, prośba o oddokowanie |
| Czujnik dokowania portu 1..3 | `{brak połączenia, połączony}` (symulowany czasem) |
| Czujnik ciśnienia śluzy 1..3 | `{niewyrównane, wyrównane}` (symulowany czasem) |
| Licznik energii | wolne jednostki `[0..2]` |
| Generator ruchu | nowy statek `{typ}`, utrata statku `{pid, sygnał}` |
| System operacyjny | zakończenie procesu potomnego, brak procesu statku |
| Operator (panel / sieć) | `awaria n`, `napraw n`, `statek <typ>`, `fala`, `shutdown` |

## 3. Obiekty (stany)

| Obiekt | Stany |
|---|---|
| Port 1..3 | wolny, zarezerwowany, dokowanie, zadokowany, oddokowanie, awaria, naprawa |
| Śluza 1..3 | zamknięta, wyrównywanie, otwarta, zamykanie |
| Obsługa w porcie 1..3 | brak, czeka na energię, trwa, zakończona |
| Energia | 0, 1, 2 wolne jednostki |
| Kolejka zgłoszeń | do 8 statków: najpierw awaryjne, potem wg kolejności |
| Statek | oczekuje, przydzielony, dokuje, zadokowany, oddokowuje, odleciał, utracony |

## 4. Algorytm (komunikat -> zmiana stanu)

Sterownik działa w pętli co najwyżej 100 ms: odbiera komunikat, zbiera zakończone procesy, sprawdza, czy porty i statki żyją, pilnuje limitów czasu i przydziela wolne porty. Każdy port ma własną pętlę z automatem portu, śluzy i obsługi.

**Przydział**
- zgłoszenie statku -> statek: oczekuje (koniec kolejki)
- wolny port i niepusta kolejka -> port: zarezerwowany, statek: przydzielony
- potwierdzenie przydziału -> port: dokowanie, statek: dokuje
- brak potwierdzenia 5 s -> port: wolny, statek: utracony

**Dokowanie i obsługa**
- połączony (3 s) -> port i statek: zadokowany, śluza: wyrównywanie
- wyrównane (2 s) -> śluza: otwarta, obsługa: czeka na energię
- wolna energia -> obsługa: trwa, energia - 1
- koniec obsługi (4 / 10 / 6 s wg typu) -> obsługa: zakończona, energia + 1, śluza: zamykanie
- 1 s -> śluza: zamknięta, statek dostaje "obsługa zakończona"
- prośba o oddokowanie -> port: oddokowanie, statek: oddokowuje
- brak połączenia (2 s) -> port: wolny, statek: odleciał

**Awarie**
- `awaria n` -> port: awaria, śluza: zamknięta, energia oddana; statek wraca na początek kolejki
- `napraw n` -> port: naprawa (pobiera energię), po 5 s: wolny, energia + 1
- utrata statku / brak procesu statku -> statek: utracony, port lub miejsce w kolejce zwolnione
- zakończenie procesu portu -> jak `awaria n`; `napraw n` uruchamia nowy proces, który przejmuje stan z pamięci dzielonej

**Operator**
- `statek <typ>` / `fala` -> generator tworzy 1 / 5 procesów statków (max 8 naraz)
- `shutdown` -> sterownik kończy procesy potomne i usuwa obiekty IPC

## 5. Współbieżność

**Procesy:** `station` (sterownik), 3 x `port`, `generator`, `gateway` (brama UDP), 0..8 x `ship` (fork + exec). Osobno: `panel` (ncurses) i `operator` (zdalna konsola).

| Mechanizm POSIX | Nazwa | Do czego |
|---|---|---|
| Pamięć dzielona | `/ss_state` | stan portów, kolejka, statki, dziennik |
| Semafor binarny | `/ss_mutex` | wyłączny dostęp do `/ss_state` |
| Semafor licznikowy | `/ss_energy` | 2 jednostki energii |
| Kolejki komunikatów | `/ss_ctrl`, `/ss_port0..2`, `/ss_gen`, `/ss_ship_<pid>` | rozmowy sterownika z resztą |

Statki nie dotykają pamięci dzielonej ani semaforów: proces statku można zabić w każdej chwili, a semafor POSIX nie zwalnia się sam.

### Możliwe problemy i rozwiązania

| Problem | Rozwiązanie |
|---|---|
| Wyścig danych | każdy dostęp do `/ss_state` pod mutexem; sekcja krytyczna: zablokuj, skopiuj, odblokuj |
| Podwójny przydział portu | przydziela tylko sterownik; sprawdzenie "wolny" i zapis "zarezerwowany" w jednej sekcji |
| Wyścig komunikatów (rezerwacja + awaria) | port wykonuje polecenia po kolei; awaria zabiera rezerwację, spóźnione dokowanie odrzucone |
| Zakleszczenie mutex + energia | z mutexem nie wolno czekać; energia przez `sem_trywait`, brak = próba w następnym cyklu |
| Zakleszczenie na kolejkach | sterownik wysyła z `O_NONBLOCK`, więc zawsze odbiera swoją kolejkę |
| Zagłodzenie | po 30 s oczekiwania statek traktowany jak awaryjny |
| Wyciek energii | flaga "trzyma energię" zmieniana razem z semaforem; po śmierci portu jednostkę oddaje sterownik |
| Sygnały | funkcja obsługi tylko ustawia flagę; `waitpid(WNOHANG)` w pętli; sygnały zablokowane na czas `fork` |
| Zabita stacja | dzieci dostają `SIGTERM` po śmierci rodzica, następny start usuwa pozostałe obiekty IPC |
| `kill -9` w sekcji krytycznej | znane ograniczenie (okno mikrosekund); rozwiązałby je `PTHREAD_MUTEX_ROBUST` |

## 6. Konfiguracja sieciowa

- UDP, IPv4, port 5555
- `./build/station` - brama słucha na `127.0.0.1`; `./build/station 0.0.0.0` - także z innych komputerów
- `./build/operator <adres>` - zdalny operator, czeka na odpowiedź do 1 s
- pakiet (max 256 B): `<znacznik_czasu_ms> <komenda> <hmac_hex>`
- klucz w `config/klucz` (tworzy `make`, prawa 600); na drugi komputer kopia np. przez `scp`
- zegary obu komputerów różnią się o mniej niż 30 s, zapora przepuszcza UDP 5555

## 7. Zastosowane zabezpieczenia

- **HMAC-SHA256** (OpenSSL) ze wspólnym kluczem: autentyczność i integralność komend
- **ochrona przed powtórzeniem**: znacznik czasu w oknie 30 s i większy od ostatnio przyjętego
- **porównanie w stałym czasie** (`CRYPTO_memcmp`)
- brama odpowiada tylko na poprawnie podpisane pakiety; za długie odrzuca przed przetwarzaniem
- brama oddzielona od sterownika: przekazuje tylko sprawdzone komendy (ten sam parser co panel)
- losowy klucz poza repozytorium, czytelny tylko dla właściciela
- bez szyfrowania: komendy nie są tajne, liczy się to, żeby nikt ich nie podrobił ani nie powtórzył

## 8. Uruchomienie

Linux albo WSL2. Pakiety: gcc, make, openssl (libssl), ncurses, do `make check` także clang-format i cppcheck.

```bash
make                     # buduje do build/, przy pierwszym razie tworzy config/klucz
./build/station          # stacja; Ctrl+C zatrzymuje i sprząta
./build/panel            # panel operatora (drugi terminal)
./build/panel fala       # jedna komenda bez ekranu
./build/operator [adres] # zdalny operator przez UDP
make slow                # wersja 3 razy wolniejsza do pokazu
make test                # testy jednostkowe i scenariusze S0-S11
make check               # to samo z sanitizerami, clang-format i cppcheck
```
