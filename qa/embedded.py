"""Compare physical sites, semantic relations and cold rebuilds for device code."""
import sys
import unittest
import kernel
from cache_check import rows
from stream import invoke


class Embedded(unittest.TestCase):
    """Share the existing byte-for-byte incremental snapshot assertions."""
    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit

    def graph(self):
        """Read the public format and retain direction, multiplicity and SDK names."""
        self.assertTrue(invoke(kernel.CLI, 'verify', self.current)['verified'])
        data = invoke(kernel.CLI, 'export', self.current)
        self.nodes = {n['id']: n for n in data['nodes']}
        self.edges = data['links']
        self.assertNotIn('PRIVATE_MARKER', str(data))
        for row in rows(self.current):
            self.assertNotIn(b'PRIVATE_MARKER', row)
        return [(self.nodes[e['source']]['name'], e['relation'], self.nodes[e['target']]['name'])
                for e in self.edges]

    def test_tabs(self):
        """A separate sketch cannot satisfy calls in this one, even in lexical mode."""
        helper = 'void blink(){ }'
        self.start({'a/project.ino':'void setup() { blink(); }', 'b/tabs.ino':helper})
        self.assertFalse(self.graph())
        self.edit({'a/tab.pde':helper})
        self.assertEqual(self.graph(), [('setup','calls','blink')])
        self.edit({'a/duplicate.ino':helper})
        self.assertFalse(self.graph())

    def test_arduino(self):
        """Exercise aliases, disabled branches, callbacks, buses and tab deletion."""
        source = '''#include <Arduino.h>
#ifdef ARDUINO
void setup() {
  pinMode(LED_BUILTIN, OUTPUT);
  attachInterrupt(digitalPinToInterrupt(2), changed, RISING);
  Serial.begin(9600);
}
#endif
void loop() {
  /* PRIVATE_MARKER */ digitalWrite(LED_BUILTIN, HIGH);
  Serial.println("digitalWrite(PRIVATE_MARKER, 1)");
  Wire.requestFrom(32, 1); SPI.transfer(0);
#if 0
  analogRead(PRIVATE_MARKER);
#endif
}'''
        self.start({'a/a.ino':source, 'a/irq.ino':'void changed() {}',
                    'b/b.ino':'void changed() {}'}, '--semantic')
        edges = self.graph()
        for edge in [('a/a.ino','entrypoint','setup'), ('a/a.ino','entrypoint','loop'),
                     ('setup','configures','LED_BUILTIN'), ('loop','writes','LED_BUILTIN'),
                     ('setup','watches','2'), ('setup','registers','changed'),
                     ('loop','reads','Wire'), ('loop','uses','SPI'), ('loop','writes','Serial')]:
            self.assertIn(edge, edges)
        self.assertNotIn(('setup','calls','changed'),edges)
        self.edit({'a/irq.ino':None})
        self.assertNotIn(('setup','registers','changed'),self.graph())
        self.edit({'a/a.ino':source.replace('LED_BUILTIN','13')})
        self.assertIn(('loop','writes','13'),self.graph())

    def test_pico(self):
        """Preserve exact registration direction and reject compound pin values."""
        text = '''#include "pico/stdlib.h"
void on_edge(unsigned pin, unsigned mask) {}
int main(void) {
 gpio_init(15); gpio_set_dir(15, 1);
 gpio_set_irq_enabled_with_callback(15, 2, true, &on_edge);
 gpio_put(15, gpio_get(16)); gpio_put(i+2, true);
 i2c_write_blocking(i2c0, 10, buf, 1, false);
}'''
        self.start({'boot.c':text}, '--semantic')
        edges = self.graph()
        for edge in [('boot.c','entrypoint','main'),('main','reads','16'),('main','writes','15'),
                     ('main','registers','on_edge'),('main','writes','i2c0')]:
            self.assertIn(edge,edges)
        self.assertEqual({n['name'] for n in self.nodes.values() if n['kind']=='pin'}, {'15','16'})
        self.edit({'boot.c':text.replace('gpio_get(16)','gpio_get(15)')})
        self.assertIn(('main','reads','15'),self.graph())

    def test_ordinary(self):
        """A spelling alone does not activate an SDK, nor does a disabled include."""
        self.start({'boot.cpp':'#if 0\n#include <Arduino.h>\n#endif\nvoid setup(){pinMode(8,0);}',
                    'main.py':'# import machine\np = Pin(2)\np.on()'},'--semantic')
        self.assertFalse(self.graph())

    def test_hal(self):
        """Disambiguate ports and keep platform evidence in signatures."""
        self.start({'hal.c':'#include "stm32f4xx_hal.h"\nvoid drive(){HAL_GPIO_WritePin(GPIOA,GPIO_PIN_5,1);}',
                    'esp.c':'#include "driver/gpio.h"\nvoid app_main(void){gpio_set_level(5,1);}'},'--semantic')
        edges = self.graph()
        self.assertIn(('drive','writes','GPIOA.GPIO_PIN_5'),edges)
        self.assertIn(('esp.c','entrypoint','app_main'),edges)
        self.assertIn('esp-idf.pin:5',[n['signature'] for n in self.nodes.values()])

    def test_micro(self):
        """Aliased imports and callbacks survive selective body edits."""
        source = '''from machine import Pin as P, Timer
led = P("LED", P.OUT)
key = P(7, P.IN)
def tick(t):
    led.toggle()
key.irq(handler=tick)
tm = Timer()
tm.init(period=100, callback=tick)
'''
        self.start({'app.py':source},'--semantic')
        edges = self.graph()
        self.assertEqual(edges.count(('app.py','registers','tick')),2)
        self.assertIn(('tick','writes','LED'),edges)
        result = self.edit({'app.py':source.replace('led.toggle()', 'led.value()')})
        self.assertTrue(result['selective'])
        self.assertIn(('tick','reads','LED'),self.graph())
        self.edit({'app.py':source.replace('led.toggle()', 'led.value(1)')})
        self.assertIn(('tick','writes','LED'),self.graph())

    def test_pwm(self):
        """Connect only named or direct Pin operands and respect a shadowing import."""
        source = ("from machine import PWM, Pin\n"
                  "p = Pin(4)\nx = PWM(p, freq=1000)\ny = PWM(Pin(8))\n"
                  "x.duty_u16(20)\ny.freq(800)\nimport unrelated as x\nx.duty_ns(50)\n")
        self.start({'main.py':source},'--semantic')
        edges = self.graph()
        self.assertIn(('x','uses','4'),edges)
        self.assertIn(('y','uses','8'),edges)
        self.assertEqual(edges.count(('main.py','writes','x')),1)
        self.assertNotIn('1000',{n['name'] for n in self.nodes.values()})

    def test_rpi(self):
        """Do not conflate device events, dataflow and direct GPIO calls."""
        source = '''import RPi.GPIO as IO
from gpiozero import LED, Button
b = Button(3)
light = LED(pin=17)
b.when_pressed = light.on
light.source = b
def notify(pin):
    IO.output(18, IO.input(22))
IO.add_event_detect(22, IO.RISING, callback=notify)
def shadow(light):
    light.on()
light = other()
light.off()
'''
        self.start({'app.py':source},'--semantic')
        edges = self.graph()
        self.assertIn(('notify','reads','22'),edges)
        self.assertIn(('notify','writes','18'),edges)
        self.assertIn(('app.py','registers','notify'),edges)
        self.assertIn(('3','triggers','17'),edges)
        self.assertIn(('3','feeds','17'),edges)
        self.assertNotIn(('shadow','writes','17'),edges)
        self.assertNotIn(('app.py','writes','17'),edges)

    def test_pio(self):
        """Programs have independent labels and opaque C SDK blocks."""
        source = '''.program blink
again:
  jmp x-- again [6]
% c-sdk {
PRIVATE_MARKER: jmp again
%}
.program pulse
again: jmp pin, again
'''
        self.start({'app.pio':source},'--semantic')
        self.assertEqual(self.graph().count(('again','jumps_to','again')),2)
        for e in self.edges:
            if e['relation']=='jumps_to':
                self.assertEqual(e['source'],e['target'])
        self.edit({'app.pio':source.replace('pin, again','pin, absent')})
        self.assertEqual(self.graph().count(('again','jumps_to','again')),1)


if __name__=='__main__':
    kernel.CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
