Low-Power Demo — iOS BLE Integration Guide
==========================================

This document describes everything an iOS developer needs to integrate the
nRF52840 firmware with a CoreBluetooth app.

----

Overview
--------

The board acts as a **BLE Peripheral**. The iOS app is the Central. Workflow::

    iOS                              Board (LPDemo)
    ───                              ──────────────
    scan + connect              →
                                ←    status notification
    write Config (sensor mask,
                  IMU Hz,
                  ENV interval) →
    write Control (START)       →
                                     [sampling begins]
    [wait N seconds / minutes]
    write Control (TRANSFER_IMU)→
                                ←    HEADER packet
                                ←    DATA packets ...
                                ←    EOF packet
    write Control (TRANSFER_ENV)→
                                ←    HEADER + DATA + EOF
    write Control (STOP)        →
                                     [sampling stops]
    write Control (CLEAR_ALL)   →
                                     [buffers erased]

----

Device
------

====================  =========================
Parameter             Value
====================  =========================
Advertising name      ``LPDemo``
BLE role              Peripheral
Max connections       1
Advertising mode      Connectable undirected
Service UUID included 128-bit custom in AD
====================  =========================

----

UUIDs
-----

All UUIDs are 128-bit (custom). Base: ``A0B40000-C5A3-F393-E0A9-E50E24DCCA9E``

=======================  ============================================================  ==============================
Characteristic           UUID                                                          Properties
=======================  ============================================================  ==============================
**LPDemo Service**       ``A0B40000-C5A3-F393-E0A9-E50E24DCCA9E``                    —
**Config**               ``A0B40001-C5A3-F393-E0A9-E50E24DCCA9E``                    Write, Write Without Response
**Control**              ``A0B40002-C5A3-F393-E0A9-E50E24DCCA9E``                    Write, Write Without Response
**Status**               ``A0B40003-C5A3-F393-E0A9-E50E24DCCA9E``                    Read, Notify
**Data**                 ``A0B40004-C5A3-F393-E0A9-E50E24DCCA9E``                    Notify
=======================  ============================================================  ==============================

Swift CBUUID constants::

    extension CBUUID {
        static let lpdemoService = CBUUID(string: "A0B40000-C5A3-F393-E0A9-E50E24DCCA9E")
        static let config        = CBUUID(string: "A0B40001-C5A3-F393-E0A9-E50E24DCCA9E")
        static let control       = CBUUID(string: "A0B40002-C5A3-F393-E0A9-E50E24DCCA9E")
        static let status        = CBUUID(string: "A0B40003-C5A3-F393-E0A9-E50E24DCCA9E")
        static let data          = CBUUID(string: "A0B40004-C5A3-F393-E0A9-E50E24DCCA9E")
    }

----

Scanning and Connecting
-----------------------

Filter by service UUID to find the board::

    centralManager.scanForPeripherals(
        withServices: [.lpdemoService],
        options: nil
    )

After ``centralManager(_:didDiscover:advertisementData:rssi:)`` fires, connect
and discover services. Cache all four characteristic objects before issuing
any commands.

----

MTU Negotiation (Important for Throughput)
------------------------------------------

iOS 9+ automatically requests ATT MTU 185 bytes. To get the maximum 247 bytes
that the firmware supports, call::

    peripheral.maximumWriteValueLength(for: .withoutResponse)   // read current
    // iOS handles MTU exchange automatically on iOS 9+;
    // no explicit call needed, but confirm MTU after connection:
    let mtu = peripheral.maximumWriteValueLength(for: .withoutResponse) + 3
    // mtu should be 247; payload per notification = mtu - 3 = 244 bytes

At 244-byte notifications and 100 Hz IMU (512 samples = 8192 bytes)::

    ceil(8192 / (244 - 3)) ≈ 34 packets  →  ~1 second transfer

----

MTU in context of notification payload
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The firmware sends at most ``ATT_MTU - 3`` bytes per notification. The Data
characteristic carries packed binary samples; no JSON, no framing overhead
beyond the 3-byte packet header.

----

Config Characteristic
---------------------

**Write 5 bytes** to configure sampling before starting capture.

Byte layout (little-endian):

.. code-block:: text

    Byte 0      sensor_mask   (bitmask, see table below)
    Bytes 1-2   imu_hz        uint16_t LE  — BMI270 ODR in Hz, 0 = disable IMU
    Bytes 3-4   env_interval  uint16_t LE  — BME680 period in seconds, 0 = disable ENV

Sensor mask bits:

======  =====================
Bit     Channel
======  =====================
0       Accelerometer (XYZ)
1       Gyroscope (XYZ)
2       Temperature
3       Pressure
4       Relative humidity
5       Gas resistance
======  =====================

Default: ``0xFF`` (all channels), IMU 100 Hz, ENV 10 s.

Valid IMU Hz values: 12, 25, 50, 100, 200.  The BMI270 driver rounds to the
nearest supported ODR.  Minimum ENV interval: 3 s (BME680 heater warm-up).

Swift example::

    var payload = Data(count: 5)
    payload[0] = 0xFF                // all channels
    payload[1] = 100; payload[2] = 0 // 100 Hz  (uint16 LE)
    payload[3] = 10;  payload[4] = 0 // 10 s    (uint16 LE)
    peripheral.writeValue(payload, for: configChar,
                          type: .withResponse)

----

Control Characteristic
----------------------

Write a **single byte** command:

======  =================  ==========================================
Value   Name               Description
======  =================  ==========================================
0x01    START_CAPTURE      Begin sensor sampling
0x02    STOP_CAPTURE       Stop sensor sampling
0x03    TRANSFER_IMU       Stream IMU ring buffer over Data char
0x04    TRANSFER_ENV       Stream ENV records over Data char
0x05    CLEAR_ALL          Erase all stored data and reset buffers
======  =================  ==========================================

Rules:

* Write Config **before** START_CAPTURE.
* Enable **Data notifications** before sending TRANSFER_IMU / TRANSFER_ENV.
* TRANSFER_IMU and TRANSFER_ENV can be sent while capturing; the transfer
  works on a snapshot of the current sample count.
* CLEAR_ALL also stops any active capture.

----

Status Characteristic
---------------------

**Read** or subscribe to **notifications** (6 bytes):

.. code-block:: text

    Byte 0      board_state    0=IDLE  1=CAPTURING  2=TRANSFERRING
    Byte 1-2    imu_count      uint16_t LE  — samples in IMU ring buffer (max 512)
    Byte 3      env_count      uint8_t      — samples in ENV NVS (max 64)
    Byte 4      imu_hz         uint8_t      — active IMU rate; 0 when not capturing
    Byte 5      env_interval   uint8_t      — active ENV interval (s); 0 when not capturing

The board sends a Status notification automatically on:

* Connection established
* Config write
* Control write
* Transfer complete

Subscribe at connect time::

    peripheral.setNotifyValue(true, for: statusChar)

----

Data Characteristic — Packet Protocol
--------------------------------------

Enable notifications before sending a transfer command::

    peripheral.setNotifyValue(true, for: dataChar)

Transfer consists of three packet types, identified by the first byte.

HEADER Packet (8 bytes)
~~~~~~~~~~~~~~~~~~~~~~~

.. code-block:: text

    Byte 0      0xFF   (HEADER marker)
    Byte 1      data_type:  0x01 = IMU,  0x02 = ENV
    Bytes 2-3   sample_count   uint16_t LE
    Bytes 4-7   total_bytes    uint32_t LE   (sample_count × sample_size)

DATA Packet (3 + N bytes)
~~~~~~~~~~~~~~~~~~~~~~~~~

.. code-block:: text

    Byte 0      0x01   (DATA marker)
    Bytes 1-2   sequence       uint16_t LE   (starts at 0, increments per packet)
    Bytes 3+    packed samples (one or more, back-to-back)

Number of samples per packet depends on negotiated MTU::

    samples_per_packet = (ATT_MTU - 3 - 3) / sample_size
    # ATT_MTU=247: (244-3)/16 = 15 IMU samples/pkt, (244-3)/16 = 15 ENV samples/pkt

EOF Packet (1 byte)
~~~~~~~~~~~~~~~~~~~

.. code-block:: text

    Byte 0      0xFE   (EOF marker)

Receiving side algorithm::

    func peripheral(_ peripheral: CBPeripheral,
                    didUpdateValueFor characteristic: CBCharacteristic,
                    error: Error?) {
        guard let data = characteristic.value, !data.isEmpty else { return }
        switch data[0] {
        case 0xFF:   handleHeader(data)
        case 0x01:   handleDataPacket(data)
        case 0xFE:   handleEOF()
        default:     break
        }
    }

----

IMU Sample Format (16 bytes, packed, little-endian)
----------------------------------------------------

.. code-block:: text

    Bytes 0-3    ts_ms      uint32_t  — milliseconds since board boot
    Bytes 4-5    ax         int16_t   — X acceleration in mm/s²
    Bytes 6-7    ay         int16_t   — Y acceleration in mm/s²
    Bytes 8-9    az         int16_t   — Z acceleration in mm/s²
    Bytes 10-11  gx         int16_t   — X angular velocity in mrad/s
    Bytes 12-13  gy         int16_t   — Y angular velocity in mrad/s
    Bytes 14-15  gz         int16_t   — Z angular velocity in mrad/s

Unit conversions::

    let accel_m_s2  = Double(ax) / 1000.0   // mm/s² → m/s²
    let accel_g     = accel_m_s2 / 9.80665  // m/s² → g
    let gyro_rad_s  = Double(gx) / 1000.0   // mrad/s → rad/s
    let gyro_dps    = gyro_rad_s * (180.0 / .pi)  // rad/s → °/s

Swift parsing example::

    struct IMUSample {
        let ts: UInt32
        let ax, ay, az: Int16   // mm/s²
        let gx, gy, gz: Int16   // mrad/s

        init?(data: Data, offset: Int) {
            guard data.count >= offset + 16 else { return nil }
            ts = data.loadLE(UInt32.self, at: offset)
            ax = data.loadLE(Int16.self,  at: offset + 4)
            ay = data.loadLE(Int16.self,  at: offset + 6)
            az = data.loadLE(Int16.self,  at: offset + 8)
            gx = data.loadLE(Int16.self,  at: offset + 10)
            gy = data.loadLE(Int16.self,  at: offset + 12)
            gz = data.loadLE(Int16.self,  at: offset + 14)
        }
    }

    // Helper (little-endian load from Data):
    extension Data {
        func loadLE<T: FixedWidthInteger>(_ type: T.Type, at offset: Int) -> T {
            var value: T = 0
            withUnsafeMutableBytes(of: &value) { ptr in
                ptr.copyMemory(from: UnsafeRawBufferPointer(
                    start: (self as NSData).bytes.advanced(by: offset),
                    count: MemoryLayout<T>.size))
            }
            return T(littleEndian: value)
        }
    }

----

ENV Sample Format (16 bytes, packed, little-endian)
----------------------------------------------------

Sensor is BME280 (temperature / pressure / humidity — no gas channel).

.. code-block:: text

    Bytes 0-3    ts_ms          uint32_t  — milliseconds since board boot
    Bytes 4-7    temp_m_deg_c   int32_t   — temperature in milli-°C
    Bytes 8-11   press_pa       uint32_t  — pressure in Pascals
    Bytes 12-15  hum_m_pct      uint32_t  — relative humidity in milli-%RH

Unit conversions::

    let temp_C     = Double(temp_m_deg_c) / 1000.0
    let press_hPa  = Double(press_pa) / 100.0
    let hum_pct    = Double(hum_m_pct)  / 1000.0

----

Complete Swift State Machine
----------------------------

Below is a minimal (non-production) sketch of the CBCentralManagerDelegate
and CBPeripheralDelegate implementation::

    class BLEManager: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate {

        var central: CBCentralManager!
        var board: CBPeripheral?
        var configChar, controlChar, statusChar, dataChar: CBCharacteristic?

        // Accumulated transfer state
        var xferType: UInt8 = 0
        var xferTotalSamples: UInt16 = 0
        var imuSamples: [IMUSample] = []
        var envSamples: [ENVSample] = []

        override init() {
            super.init()
            central = CBCentralManager(delegate: self, queue: nil)
        }

        // MARK: - Scan + Connect

        func centralManagerDidUpdateState(_ central: CBCentralManager) {
            if central.state == .poweredOn {
                central.scanForPeripherals(withServices: [.lpdemoService])
            }
        }

        func centralManager(_ c: CBCentralManager,
                            didDiscover peripheral: CBPeripheral,
                            advertisementData: [String: Any], rssi: NSNumber) {
            board = peripheral
            board?.delegate = self
            central.stopScan()
            central.connect(peripheral)
        }

        func centralManager(_ c: CBCentralManager,
                            didConnect peripheral: CBPeripheral) {
            peripheral.discoverServices([.lpdemoService])
        }

        // MARK: - Service / Characteristic Discovery

        func peripheral(_ p: CBPeripheral,
                        didDiscoverServices error: Error?) {
            guard let svc = p.services?.first(
                where: { $0.uuid == .lpdemoService }) else { return }
            p.discoverCharacteristics(
                [.config, .control, .status, .data], for: svc)
        }

        func peripheral(_ p: CBPeripheral,
                        didDiscoverCharacteristicsFor service: CBService,
                        error: Error?) {
            for c in service.characteristics ?? [] {
                switch c.uuid {
                case .config:   configChar  = c
                case .control:  controlChar = c
                case .status:   statusChar  = c
                                p.setNotifyValue(true, for: c)
                case .data:     dataChar    = c
                                p.setNotifyValue(true, for: c)
                default: break
                }
            }
            // Ready — configure and start
            sendConfig(mask: 0xFF, imuHz: 100, envInterval: 10)
        }

        // MARK: - Helpers

        func sendConfig(mask: UInt8, imuHz: UInt16, envInterval: UInt16) {
            guard let c = configChar, let p = board else { return }
            var d = Data(count: 5)
            d[0] = mask
            d[1] = UInt8(imuHz & 0xFF);   d[2] = UInt8(imuHz >> 8)
            d[3] = UInt8(envInterval & 0xFF); d[4] = UInt8(envInterval >> 8)
            p.writeValue(d, for: c, type: .withResponse)
        }

        func sendCommand(_ cmd: UInt8) {
            guard let c = controlChar, let p = board else { return }
            p.writeValue(Data([cmd]), for: c, type: .withResponse)
        }

        func startCapture()   { sendCommand(0x01) }
        func stopCapture()    { sendCommand(0x02) }
        func transferIMU()    { sendCommand(0x03) }
        func transferENV()    { sendCommand(0x04) }
        func clearAll()       { sendCommand(0x05) }

        // MARK: - Notifications

        func peripheral(_ p: CBPeripheral,
                        didUpdateValueFor characteristic: CBCharacteristic,
                        error: Error?) {
            guard let data = characteristic.value, !data.isEmpty else { return }

            switch characteristic.uuid {
            case .status:
                parseStatus(data)
            case .data:
                parseDataPacket(data)
            default:
                break
            }
        }

        func parseStatus(_ d: Data) {
            guard d.count >= 6 else { return }
            let state        = d[0]   // 0=idle 1=capturing 2=transferring
            let imuCount     = UInt16(d[1]) | (UInt16(d[2]) << 8)
            let envCount     = d[3]
            let imuHz        = d[4]
            let envInterval  = d[5]
            print("State:\(state) IMU:\(imuCount) ENV:\(envCount) " +
                  "Hz:\(imuHz) EI:\(envInterval)s")
        }

        func parseDataPacket(_ d: Data) {
            guard let marker = d.first else { return }
            switch marker {
            case 0xFF:  // HEADER
                guard d.count >= 8 else { return }
                xferType         = d[1]
                xferTotalSamples = UInt16(d[2]) | (UInt16(d[3]) << 8)
                imuSamples.removeAll()
                envSamples.removeAll()

            case 0x01:  // DATA
                guard d.count >= 4 else { return }
                let payload = d.dropFirst(3)   // skip marker + seq
                if xferType == 0x01 {          // IMU
                    var off = 0
                    while off + 16 <= payload.count {
                        if let s = IMUSample(data: Data(payload), offset: off) {
                            imuSamples.append(s)
                        }
                        off += 16
                    }
                } else {                       // ENV (BME280, 16B each)
                    var off = 0
                    while off + 16 <= payload.count {
                        if let s = ENVSample(data: Data(payload), offset: off) {
                            envSamples.append(s)
                        }
                        off += 16
                    }
                }

            case 0xFE:  // EOF
                if xferType == 0x01 {
                    print("IMU transfer done: \(imuSamples.count) samples")
                    // → persist / display imuSamples
                } else {
                    print("ENV transfer done: \(envSamples.count) samples")
                    // → persist / display envSamples
                }

            default:
                break
            }
        }
    }

----

Connection Parameters
---------------------

The firmware requests these parameters after connection:

=======================  =====
Parameter                Value
=======================  =====
Connection interval min  7.5 ms
Connection interval max  15 ms
Peripheral latency       0
Supervision timeout      4 s
=======================  =====

iOS may override these. If throughput is poor, check that the connection
interval is ≤ 30 ms in the CoreBluetooth connection event logs.

----

Error Handling Notes
--------------------

* **ENOMEM / write failure**: the firmware retries BLE notifications up to 20
  times with 10 ms sleep between retries. If the iOS app sees the transfer
  stall (no packet for > 2 s), send ``STOP_CAPTURE`` and restart.
* **Re-connect**: the board starts advertising again immediately after
  disconnect. Re-subscribe to Status and Data notifications after every new
  connection — CCC state resets on disconnect.
* **Buffer full**: the IMU ring buffer holds 512 samples. At 100 Hz that is
  5.12 seconds. Transfer or reduce the rate before the buffer wraps if you
  need older data preserved.

----

Data Storage Limits
-------------------

=======================  =============  ===========  ==========
Buffer                   Location       Capacity     Persistence
=======================  =============  ===========  ==========
IMU ring buffer          RAM            512 samples  Lost on reboot
ENV records (BME280)     Internal NVS   64 records   Survives reboot
=======================  =============  ===========  ==========

External flash expansion is planned for a future firmware revision.
