# BLE Data Transfer — iOS Integration Guide

Dokument dla iOS developera. Opisuje wszystko co trzeba wiedzieć żeby napisać aplikację pobierającą dane z płytki po BLE.

---

## Urządzenie

| Parametr | Wartość |
|---|---|
| Advertising name | `SensorBoard` |
| Rola BLE | Peripheral |
| Max połączeń | 1 |
| Tryb advertise | Connectable undirected |

---

## UUIDs

Wszystkie 128-bitowe (custom).

| Charakterystyka | UUID | Properties |
|---|---|---|
| **Sensor Service** | `1234FEF0-1234-1234-1234-123456789012` | — |
| **Control** | `1234FEF1-1234-1234-1234-123456789012` | Write, Write Without Response |
| **Status** | `1234FEF2-1234-1234-1234-123456789012` | Read, Notify |
| **Data** | `1234FEF3-1234-1234-1234-123456789012` | Notify |

W Swift:

```swift
extension CBUUID {
    static let sensorService = CBUUID(string: "1234FEF0-1234-1234-1234-123456789012")
    static let control       = CBUUID(string: "1234FEF1-1234-1234-1234-123456789012")
    static let status        = CBUUID(string: "1234FEF2-1234-1234-1234-123456789012")
    static let data          = CBUUID(string: "1234FEF3-1234-1234-1234-123456789012")
}
```

---

## Przepływ połączenia

```
iOS                                 SensorBoard
 |                                       |
 |── scan withServices:[sensorService] ──>|
 |<──────────── advertising packet ───────|
 |                                       |
 |──────────── connect ──────────────────>|
 |──── discover services/chars ─────────>|
 |──── setNotify(data, true) ───────────>|  ← wymagane przed startem
 |──── setNotify(status, true) ─────────>|  ← opcjonalne
 |──── readValue(status) ───────────────>|  ← odczyt liczby sampli
 |<──── status: {sample_count, active} ──|
 |                                       |
 |──── write(control, 0x01) ────────────>|  ← START_TRANSFER
 |<──── notify: HEADER pkt ──────────────|
 |<──── notify: DATA pkt seq=0 ──────────|
 |<──── notify: DATA pkt seq=1 ──────────|
 |         ...                           |
 |<──── notify: EOF pkt ─────────────────|
 |                                       |
 | (opcjonalnie, po zapisaniu danych)    |
 |──── write(control, 0x02) ────────────>|  ← CLEAR_BUFFER
```

**Ważne:** notyfikacje na Data muszą być włączone **zanim** wyślesz `START_TRANSFER`. Płytka sprawdza ten warunek i odrzuci komendę jeśli nie są włączone.

---

## Charakterystyka Control

Zapis jednego bajtu:

| Komenda | Bajt | Opis |
|---|---|---|
| `START_TRANSFER` | `0x01` | Rozpoczyna transfer. Płytka streamuje wszystkie dane przez Data notify. Ignorowana jeśli transfer już trwa lub notyfikacje Data są wyłączone. |
| `CLEAR_BUFFER` | `0x02` | Czyści bufor danych na płytce. Liczba sampli wraca do 0. Wywoływać dopiero **po** potwierdzeniu zapisu na telefonie. |

---

## Charakterystyka Status

### Read

Zwraca 3 bajty (little-endian):

```
Offset  Rozmiar  Typ      Pole
0       2        uint16   sample_count — liczba sampli w buforze
2       1        uint8    transfer_active — 1 jeśli transfer trwa, 0 jeśli nie
```

### Notify

Płytka wysyła notyfikację statusu gdy zmieni się stan transferu (start / koniec). Format identyczny jak Read.

---

## Charakterystyka Data — Protokół pakietów

Każda notyfikacja = jeden pakiet. Kolejność: HEADER → DATA* → EOF.

### Pakiet HEADER (zawsze pierwszy)

```
Offset  Rozmiar  Typ      Pole
0       1        uint8    type = 0xFF
1       2        uint16   sample_count (little-endian)
3       2        uint16   total_bytes  (little-endian) — łączna liczba bajtów danych
```

Po odebraniu HEADER wiesz ile bajtów danych oczekiwać.

### Pakiety DATA

```
Offset  Rozmiar  Typ      Pole
0       1        uint8    type = 0x01
1       2        uint16   seq (little-endian) — numer sekwencyjny, od 0
3       N        bytes    payload (surowe bajty sampli, N = 1..17)
```

Payloady to ciągły wycinek bufora danych. Sklejasz je po kolei wg. numeru seq — otrzymujesz surowy bufor `sample_count × 6` bajtów.

### Pakiet EOF (zawsze ostatni)

```
Offset  Rozmiar  Typ      Pole
0       1        uint8    type = 0xFE
```

Po odebraniu EOF cały transfer jest zakończony. Sprawdź czy sklejony bufor ma `total_bytes` bajtów.

### Przykład dla 50 sampli (300 bajtów)

```
Notyfikacja  1:  FF 32 00 2C 01           ← HEADER: 50 sampli, 300 bajtów
Notyfikacja  2:  01 00 00 [17 bajtów]     ← DATA seq=0, bajty 0-16
Notyfikacja  3:  01 01 00 [17 bajtów]     ← DATA seq=1, bajty 17-33
...
Notyfikacja 19:  01 11 00 [11 bajtów]     ← DATA seq=17, bajty 289-299 (ostatnie)
Notyfikacja 20:  FE                       ← EOF
```

---

## Format danych — sensor_sample

Każdy sample to **6 bajtów** packed, little-endian:

```
Offset  Rozmiar  Typ     Pole
0       4        uint32  timestamp_ms — ms od uruchomienia płytki
4       2        int16   value — wartość sensora (mock: sawtooth pattern ×10)
```

Łączny bufor: `sample_count × 6` bajtów.

---

## Implementacja Swift (CoreBluetooth)

### Skanowanie

```swift
centralManager.scanForPeripherals(
    withServices: [.sensorService],
    options: [CBCentralManagerScanOptionAllowDuplicatesKey: false]
)
```

### Discovery i włączenie notyfikacji

```swift
func peripheral(_ peripheral: CBPeripheral,
                didDiscoverCharacteristicsFor service: CBService,
                error: Error?) {
    for char in service.characteristics ?? [] {
        switch char.uuid {
        case .data:
            dataCharacteristic = char
            peripheral.setNotifyValue(true, for: char)          // wymagane
        case .status:
            statusCharacteristic = char
            peripheral.setNotifyValue(true, for: char)          // opcjonalne
            peripheral.readValue(for: char)
        case .control:
            controlCharacteristic = char
        default:
            break
        }
    }
}
```

### Start transferu

```swift
func startTransfer() {
    guard let ctrl = controlCharacteristic else { return }
    peripheral.writeValue(Data([0x01]), for: ctrl, type: .withResponse)
}
```

### Odbiór i składanie pakietów

```swift
private var receiveBuffer = Data()
private var expectedBytes = 0
private var expectedSamples = 0

func peripheral(_ peripheral: CBPeripheral,
                didUpdateValueFor characteristic: CBCharacteristic,
                error: Error?) {
    guard characteristic.uuid == .data,
          let data = characteristic.value, !data.isEmpty else { return }

    switch data[0] {

    case 0xFF: // HEADER
        guard data.count >= 5 else { return }
        let sampleCount  = UInt16(data[1]) | (UInt16(data[2]) << 8)
        let totalBytes   = UInt16(data[3]) | (UInt16(data[4]) << 8)
        expectedSamples  = Int(sampleCount)
        expectedBytes    = Int(totalBytes)
        receiveBuffer    = Data()
        receiveBuffer.reserveCapacity(expectedBytes)

    case 0x01: // DATA
        guard data.count > 3 else { return }
        receiveBuffer.append(data[3...])    // skip type(1) + seq(2)

    case 0xFE: // EOF
        if receiveBuffer.count == expectedBytes {
            let samples = parseSamples(receiveBuffer)
            // zapisz / eksportuj
            let csv = exportCSV(samples)
            print(csv)
        } else {
            print("ERROR: got \(receiveBuffer.count)B, expected \(expectedBytes)B")
        }

    default:
        break
    }
}
```

### Parsowanie sampli

```swift
struct SensorSample {
    let timestampMs: UInt32
    let value: Int16
}

func parseSamples(_ data: Data) -> [SensorSample] {
    var samples: [SensorSample] = []
    var offset = 0

    while offset + 6 <= data.count {
        let ts  = data.withUnsafeBytes {
            $0.load(fromByteOffset: offset,     as: UInt32.self).littleEndian
        }
        let val = data.withUnsafeBytes {
            $0.load(fromByteOffset: offset + 4, as: Int16.self).littleEndian
        }
        samples.append(SensorSample(timestampMs: ts, value: val))
        offset += 6
    }

    return samples
}
```

### Eksport CSV

```swift
func exportCSV(_ samples: [SensorSample]) -> String {
    var csv = "timestamp_ms,value\n"
    for s in samples {
        csv += "\(s.timestampMs),\(s.value)\n"
    }
    return csv
}
```

---

## Uwagi implementacyjne

### MTU
iOS negocjuje MTU automatycznie po połączeniu (typowo 185 bajtów na iOS 14+). Firmware wysyła pakiety zakładając 20-bajtowy payload (domyślne MTU = 23). iOS dostarcza każdy pakiet w osobnym wywołaniu `didUpdateValueFor` — **nie musisz sam składać fragmentów BLE na poziomie L2CAP**, iOS robi to za ciebie.

### Timing / throughput
Firmware dodaje 10ms przerwy między pakietami DATA, 20ms przed pierwszym DATA (po HEADER). Przy domyślnym connection interval (~30ms) pełny transfer 50 sampli trwa ~1–2 sekundy. Przy większych buforach można zmniejszyć opóźnienia po stronie firmware lub negocjować krótszy connection interval z poziomu iOS.

### Odporność na rozłączenie
Płytka przechowuje bufor przez cały czas (do momentu `CLEAR_BUFFER`). Jeśli połączenie urwie się w trakcie transferu — wystarczy połączyć się ponownie i wysłać `START_TRANSFER` jeszcze raz.

### Kolejność operacji
1. Połącz
2. Włącz notyfikacje na **Data** (konieczne)
3. *Opcjonalnie* włącz notyfikacje na **Status**, odczytaj **Status**
4. Wyślij `START_TRANSFER` (0x01)
5. Zbieraj pakiety aż do EOF
6. Po zapisaniu danych wyślij `CLEAR_BUFFER` (0x02) jeśli chcesz wyczyścić bufor

### Budowanie projektu (firmware)

```bash
# z folderu workspace NCS/Zephyr
west build -b nrf52840dk/nrf52840 low-power-demo/samples/ble_data_transfer
west flash
```
