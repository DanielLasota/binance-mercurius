# Binance Mercurius

Wybiera dla Unhuman **6 adresów IPv4** po osobnym pomiarze Trade i Depth na Spot, USD-M i COIN-M. Ten sam adres IP może wygrać kilka razy. Program testuje **maksymalnie 4 IP naraz** przez WebSocket.

## 1. Zbuduj na EC2 z Amazon Linux 2023

```bash
sudo dnf install -y git
git clone https://github.com/DanielLasota/binance-mercurius.git
cd binance-mercurius
./setup.sh
```

Przy aktualizacji wykonaj `git pull && ./setup.sh`. Wszystkie polecenia uruchamiaj w katalogu repozytorium z `config.json`.

## 2. Zbierz IP

```bash
./build-aws/mercurius --discover-only --discover-secs 120
```

Budżet wynosi 300 s **na domenę**. Kolejne uruchomienia uzupełniają lokalny cache. `--use-cache` wybiera IP widziane w ostatnich 24 h.

## 3. Tournament

```bash
sudo ./build-aws/mercurius \
  --mode t-diff
  --endpoint spot-ws \
  --stream-type trade \
  --use-cache \
  --timestamp nic \
  --interface enp39s0 \
  --rounds 20
```

| Rynek | `--endpoint` | Pary | Pola w `sCfg` |
|---|---|---:|---|
| Spot | `spot-ws` | 49 | `spotTradeIp`, `spotDepthIp` |
| USD-M | `usdm-ws` | 49 | `usdMFuturesTradeIp`, `usdMFuturesDepthIp` |
| COIN-M | `coinm-ws` | 20 | `coinMFuturesTradeIp`, `coinMFuturesDepthIp` |

Domyślnie każdy rynek uruchamia kolejno Trade i Depth. Opcja `--stream-type trade` lub `--stream-type depth` ogranicza turniej WS i wynik `sCfg` do wybranego strumienia. Listy par są w [Pairs.hpp](Pairs.hpp).


### Tryb pomiaru WebSocket

- Domyślny `--mode relative` porównuje czas odbioru tego samego zdarzenia na wszystkich aktywnych IP. Dla Depth muszą się zgadzać symbol, `U` i `u`.
- `--mode t-diff` liczy każdą wiadomość osobno, również przy jednym IP lub różnych oknach Depth. Dla Spot Depth mierzy `RX - E`, dla pozostałych strumieni `RX - T`. Źródło RX wybiera `--timestamp app|kernel|nic`. Wyniki w µs zachowują znak i zależą od synchronizacji zegarów.

W trybie `t-diff` po błędach i rozłączeniach o kolejności decydują p50, p95, p99 i na końcu WS ping. Każde IP może mieć inny zestaw próbek. Raport pomija `coverage` i `win`.

## 4. Wklej wynik do Unhuman

Skopiuj pola z końcowego JSON do `sCfg` w `LinuxCfg.json`. **Puste pole oznacza brak zwycięzcy**. Zachowaj poprzedni adres i powtórz pomiar tego rynku. Mercurius nie edytuje konfiguracji Unhuman.

## Jak działa turniej

- Grupy startują kolejno. Z 3–4 IP awansują dwa, z pary jedno. Przed każdym etapem program losuje grupy na nowo.
- Każda runda zaczyna się od 1 s rozgrzewki. Czas pomiaru na grupę zależy od liczby IP w etapie. Powyżej 40 IP trwa 1 × 3 s, przy 17–40 IP 1 × 5 s, przy 9–16 IP 1 × 10 s, a przy 5–8 IP 2 × 10 s. Finał (do 4 IP) trwa domyślnie 5 × 15 s. `--rounds` zmienia tylko liczbę rund finału WS.
- Przy 100 IP typowy przebieg to **100 → 50 → 26 → 14 → 8 → 4**. To około 6 minut na strumień plus DNS, połączenia i przerwy.
- W trybie `relative` metryka `WS lag` pokazuje, ile µs po pierwszym odbiorcy dotarło to samo zdarzenie. W rankingu najpierw liczą się błędy i rozłączenia, potem pokrycie zdarzeń i najniższe p50, p95 oraz p99.

**REST** działa osobno i mierzy wszystkie IP równolegle. Użyj `--endpoint spot-rest`, `usdm-rest` lub `coinm-rest`. Tylko REST obsługuje `--write-host`. Opcja `--restore-host` przywraca **cały** plik `/etc/hosts` z kopii.

Pozostałe opcje wyświetlisz poleceniem `./build-aws/mercurius --help`.
