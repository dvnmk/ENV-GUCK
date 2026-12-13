# Recovery checks

Run the host regression tests (Python 3 and a C++ compiler required):

```sh
python3 C6-ENV-III-WEBSERVER/tests/test_history_writer.py
python3 C6-ENV-III-WEBSERVER/tests/test_sensor_recovery.py
```

These extract the actual writer/recovery functions from the sketch and use
simulated network, clock and sensor APIs. They do not validate ESP32 hardware.

## Behavior

- History responses have a five-second total write budget, use nonblocking
  socket sends, and close the connection on completion or failure.
- Invalid readings immediately become JSON null (shown as `--`). History samples
  are skipped while any sensor reading is invalid; existing history is retained.
- Three consecutive failed readings trigger reinitialization of that sensor and
  its shared I2C bus. Three reinitializations without a valid reading, followed by
  another three failures, trigger a reboot after a ten-second delay.
- A valid reading resets that sensor's failure/recovery counters.
- QMP health checks require chip-ID and full raw-register reads before and after
  the library update, plus finite/range checks. These detect persistent bus faults;
  they cannot guarantee the integrity of every internal library transaction.

## On-device acceptance checks

1. Flash using your normal board/partition settings. Check current readings and
   `/api/history` JSON, including after the history ring fills.
2. Disable the AP for two minutes and restore it. Verify HTTP by IP and env3.local.
3. Disable the AP for over ten minutes; confirm the offline-restart serial log.
4. Simulate a sensor/bus failure safely for the hardware. Verify `--`, recovery
   logs, recovery after restoration, and eventual reboot if the fault persists.
5. With a populated history buffer, request history from a throttled/non-reading
   client. Check that normal sampling resumes after the response deadline.
6. Capture serial logs during a 48–72-hour soak test; inspect reset reasons,
   free/minimum heap and sensor recovery messages.

Host compile was checked with ESP32 Arduino core 3.3.11 and generic
`esp32:esp32:esp32c6`; this does not replace your board-specific upload settings.
