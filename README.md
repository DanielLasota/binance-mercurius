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

Skrypt sprawdza SHA-256 pobranych archiwów CMake, c-ares i nlohmann/json.
Zależności projektu oraz wyniki kompilacji trafiają do `build-aws/`.
Po udanym CTest plik `build-aws/mercurius` wskazuje na ostatnią przetestowaną
wersję. Po `git pull` ponownie uruchom skrypt z wybraną opcją kompilatora.
Jeżeli masz mało RAM, ogranicz równoległość przez
`CMAKE_BUILD_PARALLEL_LEVEL=1 ./setup.sh`.

Skrypt wyświetla możliwości timestampingu domyślnego interfejsu. Nie zmienia
ustawień ENA ani `/etc/hosts`. Zacznij od `kernel`. Do `nic` potrzebujesz
sprzętowego odbioru, zegara PHC i filtra RX dla całego ruchu.
Sprawdź [wymagania AWS dla PHC i ENA](https://docs.aws.amazon.com/AWSEC2/latest/UserGuide/configure-ec2-ntp.html).

W dalszych przykładach po instalacji skryptem używaj `./build-aws/mercurius`
w miejscu `./build/mercurius`.

## Ręczna kompilacja na Linuksie

Linux, C++23. Wymaga CMake, pkg-config, OpenSSL 3 z systemowym magazynem CA,
c-ares >= 1.28 z obsługą wątków i nagłówków nlohmann/json.

```sh
source /opt/intel/oneapi/setvars.sh
cmake -S . -B build -DCMAKE_CXX_COMPILER=icpx
cmake --build build
ctest --test-dir build --output-on-failure

./build/mercurius --endpoint spot-ws --timestamp kernel --rounds 10
./build/mercurius --endpoint usdm-rest --timestamp app
./build/mercurius --endpoint coinm-ws --timestamp nic --interface eth0
```

Program czyta `config.json` z bieżącego katalogu. CMake kopiuje go też do
katalogu budowania. Wybierz `spot-ws`, `usdm-ws`, `coinm-ws`, `spot-rest`,
`usdm-rest` lub `coinm-rest`. Domyślnie wykonuje 5 rund w trybie `app`.

## Pomiar

Każdy resolver (1.1.1.1 i 8.8.8.8) dostaje trzy zapytania A bez lokalnego
cache i bez odczytu hosts. Każda runda otwiera równolegle nowe połączenie
do każdego unikalnego IPv4. SNI, weryfikacja certyfikatu i HTTP Host
używają nazwy z URL.

- `connect` i `TLS` mierzą czas wywołań zegarem monotonicznym. `TCP_INFO`
  to wygładzony RTT jądra po handshake TLS.
- `REST RTT` mierzy czas od wysłania GET do odbioru odpowiedzi `{}` z `ping`.
- `WS ping` mierzy Ping/Pong. Program zbiera dane przez około 2 s na rundę.
  Jeśli nadal czeka na Pong, wydłuża okno do 5 s. Subskrybuje
  `btcusdt@bookTicker` (COIN-M używa `btcusd_perp@bookTicker`).
  `WS lag` to opóźnienie względem pierwszego odbiorcy tej samej aktualizacji
  `u`. Wliczane są tylko aktualizacje wspólne dla wszystkich udanych
  połączeń w rundzie. Zera oznaczają pierwsze miejsce lub remis.

Wyniki są w mikrosekundach. Percentyle używają metody nearest rank,
jitter to odchylenie standardowe populacji. Najpierw liczy się najmniejsza
suma błędów i rozłączeń, następnie p50 i p95 REST RTT lub WS lag.
Remis WS rozstrzyga p50 Ping/Pong. Bez wspólnych próbek dla wielu IP
nie ma zwycięzcy WS. Przy jednym IP wystarcza udana próba WS.
Przy pięciu próbkach p95 i p99 są równe maksimum.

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

```sh
sudo ./build/mercurius --endpoint spot-ws --write-host
sudo ./build/mercurius --restore-host
```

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
