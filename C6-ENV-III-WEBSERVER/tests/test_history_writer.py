"""Host regression tests for the actual sketch's writer (no ESP32 required)."""
import pathlib
import subprocess
import tempfile

sketch = (pathlib.Path(__file__).parents[1] / 'C6-ENV-III-WEBSERVER.ino').read_text()
writer = sketch[sketch.index('class JsonChunkWriter {'):sketch.index('\nvoid handleHistory()')]
harness = r'''
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <algorithm>
#include <sys/socket.h>
uint32_t clockMs = 0;
uint32_t millis() { return clockMs; }
void delay(unsigned n) { clockMs += n; }
const uint32_t HISTORY_RESPONSE_TIMEOUT = 5000;
const int HISTORY_SIZE = 1440;
int historyCount = 0, historyIndex = 0;
bool online = true, stalled = false;
std::string output;
struct WiFiClient {
  bool connected() { return online; }
  int fd() { return 1; }
  void stop() { online = false; }
};
struct Server { WiFiClient client() { return {}; } } server;
int fakeSend(int, const void* data, size_t size, int) {
  if (stalled) { errno = EAGAIN; return -1; }
  size = std::min(size, size_t(17)); // exercise partial sends
  output.append(static_cast<const char*>(data), size);
  return int(size);
}
void numberToText(float n, char* b, size_t size) { snprintf(b, size, "%.2f", n); }
'''
harness += writer.replace('::send(', '::fakeSend(')
harness += r'''
int main() {
  {
    JsonChunkWriter writer;
    std::string text(4097, 'x');
    writer.append(text.c_str()); writer.flush();
    assert(output == text);
  }
  output.clear();
  {
    historyCount = HISTORY_SIZE; historyIndex = 5;
    float values[HISTORY_SIZE];
    for (int i = 0; i < HISTORY_SIZE; ++i) values[i] = i;
    JsonChunkWriter writer;
    writer.writeHistoryArray(values); writer.flush();
    assert(output.substr(0, 5) == "5.00,");
    assert(output.substr(output.size() - 4) == "4.00");
    assert(std::count(output.begin(), output.end(), ',') == HISTORY_SIZE - 1);
  }
  for (uint32_t start : {0u, UINT32_MAX - 1000u}) {
    clockMs = start; online = true; stalled = true;
    JsonChunkWriter writer;
    writer.append(std::string(4097, 'x').c_str()); writer.flush();
    assert(!online);
    assert(uint32_t(clockMs - start) == HISTORY_RESPONSE_TIMEOUT);
  }
  stalled = false; output.clear(); online = false;
  JsonChunkWriter writer;
  writer.append("disconnected"); writer.flush();
  assert(output.empty());
}
'''
with tempfile.TemporaryDirectory() as temp:
    source = pathlib.Path(temp) / 'test.cpp'
    binary = pathlib.Path(temp) / 'test'
    source.write_text(harness)
    subprocess.run(['c++', '-std=c++11', str(source), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print('PASS: partial writes, full history, timeout, millis rollover, disconnected client')
