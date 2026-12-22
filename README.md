# binance-mercurius

## Amazon Linux 2023 na EC2

Na świeżej instancji zaloguj się jako `ec2-user` i wykonaj w Bashu

```bash
sudo dnf install -y git
git clone https://github.com/DanielLasota/binance-mercurius.git
cd binance-mercurius
./setup.sh
./build-aws/mercurius --endpoint spot-ws --timestamp kernel --rounds 1
```

Jeśli masz już repozytorium, zacznij od `./setup.sh` w jego katalogu.
Skrypt korzysta z `sudo` przy instalacji pakietów przez DNF. Wymaga dostępu
do repozytoriów Amazon Linux, GitHuba i w przypadku instalacji oneAPI
do repozytorium Intela.

- **x86_64** — domyślnie Intel oneAPI `icpx`. Polecenie `./setup.sh --gcc`
  wybiera GCC 14 i pomija instalację oneAPI. W testowym obrazie x86_64
  same pakiety oneAPI z zależnościami zajęły około 3,1 GiB po instalacji.
- **Graviton (aarch64)** — skrypt wybiera GCC 14.

Skrypt sprawdza SHA-256 pobranych archiwów CMake, c-ares, simdjson i nlohmann/json.
Zależności projektu oraz wyniki kompilacji trafiają do `build-aws/`.
Po udanym CTest plik `build-aws/mercurius` wskazuje na ostatnią przetestowaną
wersję. Po `git pull` ponownie uruchom skrypt z wybraną opcją kompilatora.
Jeżeli masz mało RAM, ogranicz równoległość przez
`CMAKE_BUILD_PARALLEL_LEVEL=1 ./setup.sh`.

Skrypt wyświetla możliwości timestampingu domyślnego interfejsu. Nie zmienia
ustawień ENA ani `/etc/hosts`. Zacznij od `kernel`. Do `nic` potrzebujesz
sprzętowego odbioru, zegara PHC i filtra RX dla całego ruchu.
Sprawdź [wymagania AWS dla PHC i ENA](https://docs.aws.amazon.com/AWSEC2/latest/UserGuide/configure-ec2-ntp.html).

## Ręczna kompilacja na Linuksie

Linux, C++23. Wymaga CMake, pkg-config, OpenSSL 3 z systemowym magazynem CA,
c-ares >= 1.28 z obsługą wątków, nlohmann/json i simdjson (testowano 3.12.3).

```sh
source /opt/intel/oneapi/setvars.sh
cmake -S . -B build -DCMAKE_CXX_COMPILER=icpx
cmake --build build
ctest --test-dir build --output-on-failure
```

## Składnia

```text
./build-aws/mercurius [--endpoint <nazwa>] [opcje]
```

Po ręcznej kompilacji użyj `./build/mercurius` zamiast `./build-aws/mercurius`.
Program czyta `config.json` z bieżącego katalogu. CMake kopiuje go również
do katalogu budowania.

## Wynik dla Unhuman

Bez `--endpoint` program bada kolejno Spot, USD-M i COIN-M. Na każdym rynku
raz zbiera adresy IP, po czym osobno mierzy Trade i Depth na tej samej puli.
Każdy strumień ma osobny turniej. Jednocześnie działają maksymalnie cztery
połączenia WS, każde ze wszystkimi parami rynku.

```bash
./build-aws/mercurius --timestamp kernel
sudo ./build-aws/mercurius --timestamp nic --interface ens5
```

Na końcu program wypisuje tabelę i obiekt JSON. Wklej jego pola do istniejącego
`sCfg` w Unhuman. Zachowaj pozostałe ustawienia.

| Rynek | Pary | Trade | Depth |
|---|---:|---|---|
| Spot | 49 | `spotTradeIp` | `spotDepthIp` |
| USD-M | 49 | `usdMFuturesTradeIp` | `usdMFuturesDepthIp` |
| COIN-M | 20 | `coinMFuturesTradeIp` | `coinMFuturesDepthIp` |

Wybór jednego rynku WS ogranicza JSON do jego dwóch pól. To samo IP może
wygrać kilka pomiarów. Brak wyniku pozostawia puste pole i oznacza kod wyjścia 1.
Pozostałe pomiary trwają dalej. Program nie zapisuje konfiguracji Unhuman.

Zestawy w `Pairs.hpp` są stałe. Spot i USD-M odpowiadają listom Unhuman.
COIN-M obejmuje do 50 aktywnych perpetual według liczby transakcji z 24 h
(w chwili wyboru dostępnych było 20). Po zmianie instrumentów zaktualizuj
listy i test liczebności. Przy małym ruchu część symboli może nie wysłać zdarzeń.

## Endpointy

| `--endpoint` | Rynek |
|---|---|
| `spot-ws` | Spot WebSocket |
| `usdm-ws` | USDⓈ-M Futures WebSocket |
| `coinm-ws` | COIN-M Futures WebSocket |
| `spot-rest` | Spot REST |
| `usdm-rest` | USDⓈ-M Futures REST |
| `coinm-rest` | COIN-M Futures REST |

## Argumenty

| Argument | Działanie |
|---|---|
| `--timestamp app` | Timestamp aplikacji (domyślny) |
| `--timestamp kernel` | Timestamp jądra Linux |
| `--timestamp nic` | Sprzętowy timestamp karty sieciowej |
| `--interface ens5` | Interfejs wymagany w trybie `nic`. Zastąp `ens5` nazwą swojego interfejsu. |
| `--rounds 10` | Liczba rund finału WS lub pomiaru REST (domyślnie 5, dla REST z `--discover-secs` lub `--use-cache` jedna) |
| `--discover-only` | Tylko zbieranie IPv4 do pliku, domyślnie do 300 s |
| `--discover-secs 60` | Budżet czasu na DNS. Bez `--discover-only` potem mierzy IP z tego przebiegu |
| `--use-cache` | Benchmark adresów widzianych w ostatnich 24 h, bez zapytań DNS |
| `--write-host` | Tylko REST. Jednorazowy backup i zapis zwycięskiego IP do `/etc/hosts` |
| `--restore-host` | Przywrócenie całego pliku z `/etc/hosts.bak` |
| `--self-test` | Testy wewnętrzne |
| `--help` | Pomoc |

**Brak fallbacku timestampów.** Niedostępne źródło oznacza błąd.

## Przykłady

```bash
# Podstawowy
./build-aws/mercurius --endpoint spot-ws

# Kernel
./build-aws/mercurius --endpoint usdm-ws --timestamp kernel --rounds 5

# Hardware NIC
sudo ./build-aws/mercurius --endpoint usdm-ws --timestamp nic --interface ens5

# REST
./build-aws/mercurius --endpoint usdm-rest --timestamp kernel --rounds 20

# Benchmark i zapis zwycięzcy
sudo ./build-aws/mercurius --endpoint usdm-rest --timestamp kernel --write-host

# Przywrócenie backupu
sudo ./build-aws/mercurius --restore-host

# Testy
./build-aws/mercurius --self-test
```

## Spot WebSocket na EC2 krok po kroku

Uruchamiaj polecenia w katalogu repozytorium. Przykłady zakładają, że
`enp39s0` ma aktywny filtr RX dla całego ruchu i dostępny zegar PHC.

### 1. Kompilacja

```bash
./setup.sh
```

### 2. Zbieranie IP przez DNS z budżetem 5 minut

```bash
./build-aws/mercurius \
  --endpoint spot-ws \
  --discover-only \
  --discover-secs 300
```

Program zapisuje wyniki w `.mercurius-stream.binance.com.json`.
Możesz powtarzać ten krok, aby uzupełniać historię bez otwierania połączeń WS.

### 3. Benchmark z cache (zalecany)

Program mierzy wszystkie adresy widziane w ostatnich 24 godzinach.

```bash
sudo ./build-aws/mercurius \
  --endpoint spot-ws \
  --use-cache \
  --timestamp nic \
  --interface enp39s0 \
  --rounds 1
```

### Alternatywnie — zbieranie IP i benchmark jednym poleceniem

Zamiast kroków 2 i 3 możesz zebrać adresy i od razu zmierzyć tylko te IP,
które DNS zwrócił w bieżącym przebiegu. Program również aktualizuje cache.

```bash
sudo ./build-aws/mercurius \
  --endpoint spot-ws \
  --discover-secs 300 \
  --timestamp nic \
  --interface enp39s0 \
  --rounds 1
```

## Zbieranie IP

Zwykły benchmark wysyła po trzy zapytania A do 1.1.1.1 i 8.8.8.8.
`--discover-only` lub `--discover-secs` dodaje 9.9.9.9, 208.67.222.222
i resolver AWS VPC 169.254.169.253. Każdy resolver jest odpytywany po
najkrótszym TTL z jego odpowiedzi A i CNAME (minimum 1 s). Po błędzie
ponawia próbę po 5 s. Program kończy zbieranie, gdy nie ma już czasu
na kolejne zapytanie lub każdy resolver zwrócił co najmniej trzy odpowiedzi
bez nowych IP od ostatniego odkrycia. To nie gwarantuje kompletności puli.
Rozpoczęte zapytanie może zakończyć się po upływie budżetu.

`unique` i `new` dotyczą bieżącego przebiegu. `history` liczy wszystkie
IP zapisane w `.mercurius-<host>.json` w bieżącym katalogu. Po każdej
udanej odpowiedzi program aktualizuje `first_seen`, `last_seen` (czas Unix
w sekundach) i `seen_count` (liczba odpowiedzi zawierających IP).
Uruchamiaj jeden zapisujący proces na host. Okno 24 h dla `--use-cache`
jest kryterium wyboru kandydatów do pomiaru. Adres mógł już zniknąć z DNS.

Dla `stream.binance.com` program uwzględnia obydwa strumienie w jednym
[limicie Spot](https://github.com/binance/binance-spot-api-docs/blob/master/web-socket-streams.md#websocket-limits)
300 prób na 5 minut. Każdą rundę liczy od jej zakończenia i w razie potrzeby
czeka przed kolejną.
Limit Binance obejmuje także inne procesy i uruchomienia z tego IP, których
Mercurius nie widzi. Samo zbieranie DNS nie otwiera połączeń WS.

## Turniej WebSocket

Przed każdym etapem eliminacji program losuje grupy o zbliżonej wielkości
i mierzy je kolejno. Z grupy trzech lub czterech IP awansują dwa najlepsze,
z pary jedno. Przykładowo pięć adresów dzieli się na grupy po trzy i dwa.
Awansować mogą tylko adresy z udaną próbą. Jeśli o awansie musi rozstrzygnąć
opóźnienie, a brakuje wspólnych próbek, strumień kończy się bez wyniku.
Każdy etap zaczyna z czystymi statystykami.

| IP na początku etapu | Rundy na grupę | Pomiar w rundzie |
|---|---:|---:|
| 41 i więcej | 1 | 5 s |
| 17–40 | 1 | 10 s |
| 9–16 | 1 | 15 s |
| 5–8 | 2 | 20 s |
| 1–4 (finał) | `--rounds`, domyślnie 5 | 30 s |

Przy 100 IP i udanych próbach kolejne etapy obejmują 100 → 50 → 26 → 14 → 8 → 4 IP.
Z rozgrzewkami daje to około 12 minut na jeden strumień plus czas zestawiania
połączeń, DNS, przerwy i ewentualne oczekiwanie na limit Spot.
Przy maksymalnie czterech IP program od razu przechodzi do finału.
O przypisaniu połączeń do kolejek RX decyduje RSS karty sieciowej.
Kilka połączeń może trafić do tej samej kolejki.

## Pomiar

Zapytania DNS pomijają lokalny cache c-ares i plik hosts.
Każda runda otwiera równolegle nowe połączenia do IP bieżącej grupy WS
lub wszystkich kandydatów REST. SNI, weryfikacja certyfikatu i HTTP Host
używają nazwy z URL.

- `connect` i `TLS` mierzą czas wywołań zegarem monotonicznym. `TCP_INFO`
  to wygładzony RTT jądra po handshake TLS.
- `REST RTT` mierzy czas od wysłania GET do odbioru odpowiedzi `{}` z `ping`.
- `WS ping` mierzy Ping/Pong. Po zakończeniu prób połączenia w grupie
  następują 3 s rozgrzewki, potem wspólne okno pomiaru zgodnie z tabelą.
- Combined streams używają `@trade` i `@depth@100ms` na adresach z
  `config.json`. Spot dodaje `&timeUnit=microsecond`. Nie pobieramy snapshotów.
- `WS lag` mierzy różnicę względem pierwszego odbiorcy tego samego zdarzenia.
  Kluczem jest symbol oraz `t` dla Trade lub para `U`, `u` dla Depth. Liczy się
  pierwsza kopia zdarzenia wspólnego dla wszystkich udanych połączeń rundy.
  Potrzeba co najmniej dwóch takich połączeń. Przy jednym kandydacie wystarczy
  poprawna próba, bez wyliczania opóźnienia względnego.

Czasy są w mikrosekundach. Percentyle stosują nearest rank, jitter to odchylenie
standardowe populacji. W `WS lag` każde zdarzenie ma równą wagę.
`Symbol-weighted` to średnia percentyli obliczonych oddzielnie dla symboli
ze wspólnymi próbkami. `win` uwzględnia wszystkie remisy na pierwszym miejscu.
`coverage` porównuje unikalne zdarzenia IP z sumą zbiorów zdarzeń w jego
udanych rundach. Przepustowość podaje liczbę wiadomości i MiB treści JSON
na sekundę pomiaru. `symbols` pokazuje liczbę aktywnych par względem listy.

W rankingu WS wymagane są próbki. Dalej decydują kolejno najmniejsza suma
błędów i rozłączeń, największe pokrycie zaokrąglone do 0,1 punktu procentowego,
najniższe p50, p95 i p99 `WS lag`, największy udział wygranych zdarzeń
i najniższe p50 Ping/Pong. Liczba wygranych rund pokazuje stabilność wyniku.
Dla REST decydują błędy i rozłączenia, następnie p50 i p95 RTT.

## Timestamp odbioru

- `app` używa CLOCK_MONOTONIC po SSL_read.
- `kernel` używa programowego SCM_TIMESTAMPING i CLOCK_REALTIME.
- `nic` wymaga sprzętowych timestampów RX dla **całego ruchu TCP**,
  dostępu do /dev/ptpN i możliwości powiązania gniazda z interfejsem.
  Sprawdź `ethtool -T eth0` i skonfiguruj filtr RX ALL w sterowniku.
  Program nie zmienia globalnych ustawień karty. Początek RTT odczytuje
  z zegara PHC tej karty, koniec z surowego timestampu sprzętowego.

Brak wymaganego znacznika oznacza błąd próby. Program nie przełącza źródła.
RTT obejmuje lokalną wysyłkę, nie jest pomiarem sprzętowym TX–RX.

W trybach kernel i nic znacznikiem wiadomości jest czas odbioru ostatniego
bajtu rekordu TLS kończącego wiadomość. Kilka ramek w jednym rekordzie
dzieli timestamp. Przy fragmentacji liczy się rekord kończący ostatnią
ramkę. Linux może scalić segmenty TCP i zachować jeden czas dla całej
grupy. Wyłącz GRO/LRO na interfejsie pomiarowym, jeśli zależy Ci na
rozdzielczości pakietowej. Gniazdo TCP nie odtworzy utraconych znaczników.

## Zapis i przywracanie /etc/hosts

`--write-host` przed pierwszą zmianą tworzy `/etc/hosts.bak`. Jeśli kopia
już istnieje, program jej nie nadpisuje. Zwycięskie IPv4 zapisuje w wierszu
zakończonym `# BINANCE-EDGE`. Kolejne uruchomienia aktualizują tylko tak
oznaczone wpisy dla wybranej domeny. Ręczne wpisy pozostają bez zmian.
Jeśli dotyczą tej samej domeny, program ostrzega, bo system może nadal
używać ręcznie przypisanego adresu.

**`--restore-host` przywraca całą zawartość pliku z kopii**, więc cofa także
późniejsze ręczne edycje. Działa bez konfiguracji i benchmarku. Kopia
pozostaje dostępna do kolejnego przywrócenia.

Obie operacje wymagają uprawnień do zapisu w `/etc`. Program zachowuje
właściciela, grupę i tryb pliku. Jeśli `/etc/hosts` zniknął, odtwarza je
z kopii. Zapisuje plik tymczasowy w tym samym katalogu, wykonuje `fsync`,
atomowe `renameat2` i `fsync` katalogu. Nie obsługuje dowiązań symbolicznych
ani osobnego bind mount pliku `/etc/hosts`.
