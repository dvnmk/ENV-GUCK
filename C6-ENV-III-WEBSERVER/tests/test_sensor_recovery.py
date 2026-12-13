"""Exercise the sketch's recovery state machine with simulated sensor failures."""
import pathlib
import subprocess
import tempfile

sketch = (pathlib.Path(__file__).parents[1] / 'C6-ENV-III-WEBSERVER.ino').read_text()
function = sketch[sketch.index('void updateSensors()'):sketch.index('\nvoid setup()')]
harness = r'''
#include <cassert>
#include <cmath>
#include <cstdint>
using std::isfinite;
const int SHT3X_I2C_ADDR=0x44, QMP6988_SLAVE_ADDRESS_L=0x70;
const uint8_t SENSOR_FAILURE_LIMIT=3, SENSOR_RECOVERY_LIMIT=3;
uint8_t shtFailures=0, qmpFailures=0, shtRecoveries=0, qmpRecoveries=0;
float temperature=NAN, humidity=NAN, pressure=NAN, altitude=NAN;
struct Bus { void setTimeOut(int) {} } Wire;
struct Log { template<class... T> void printf(const char*, T...) {} } Serial;
struct Sensor {
  bool ok=true;
  int begins=0;
  float cTemp=20, humidity=50, pressure=101325, altitude=0;
  bool update() { return ok; }
  void begin(Bus*, int, int, int, unsigned) { ++begins; }
} sht3x, qmp;
bool communication=true, restarted=false;
bool qmpCommunicationOK() { return communication; }
void restartAfterSensorFailure(const char*) { restarted=true; }
'''
harness += function
harness += r'''
int main() {
  updateSensors(); assert(temperature==20 && pressure==101325);
  sht3x.ok=false;
  updateSensors(); assert(std::isnan(temperature) && pressure==101325);
  updateSensors(); updateSensors();
  assert(sht3x.begins==1 && shtRecoveries==1 && qmp.begins==0);
  sht3x.ok=true; updateSensors(); assert(shtRecoveries==0 && shtFailures==0);
  // QMP's update returns true even when communication has failed.
  communication=false;
  for(int i=0;i<9;++i) updateSensors();
  assert(qmp.begins==3 && !restarted && std::isnan(pressure));
  for(int i=0;i<3;++i) updateSensors();
  assert(restarted);
  communication=true; updateSensors(); assert(qmpRecoveries==0);
  qmp.pressure=0; updateSensors(); assert(std::isnan(pressure));
  sht3x.humidity=101; updateSensors(); assert(std::isnan(humidity));
}
'''
with tempfile.TemporaryDirectory() as temp:
    source = pathlib.Path(temp) / 'test.cpp'
    binary = pathlib.Path(temp) / 'test'
    source.write_text(harness)
    subprocess.run(['c++', '-std=c++11', str(source), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print('PASS: invalidation, independent recovery, recovery reset, reboot escalation, range checks')
