"""Exercise board graph queries and compare updated artifacts with cold builds."""
from hashlib import sha1
from pathlib import Path
import sys
import unittest
import kernel
import embedded


class Boards(unittest.TestCase):
    """Read both graph exports and raw cache rows to detect option leaks."""
    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit
    graph = embedded.Embedded.graph

    def test_profiles(self):
        """Each environment and sketch profile retains its own board selection."""
        sketch = """default_fqbn: arduino:avr:mega:cpu=PRIVATE_MARKER
default_profile: bench
profiles:
    bench:
        fqbn: "arduino:avr:uno"
        libraries:
            - PRIVATE_MARKER
    pico:
        fqbn: rp2040:rp2040:rpipico
"""
        env = """[env]
framework=arduino, espidf
[env:control]
platform = espressif32@6.3.2
board = esp32dev ; PRIVATE_MARKER
build_flags=-DWIFI=PRIVATE_MARKER
[env:other]
extends = env:control
board=${env.board}
"""
        self.start({'fw/sketch.yaml': sketch, 'platformio.ini': env}, '--semantic')
        edges = self.graph()
        self.assertIn(('env:other', 'uses', 'env:control'), edges)
        self.assertIn(('default_profile', 'uses', 'bench'), edges)
        for pair in [('bench', 'arduino:avr:uno'), ('pico', 'rp2040:rp2040:rpipico'),
                     ('env:control', 'esp32dev'), ('env', 'arduino'), ('env', 'espidf')]:
            self.assertIn((pair[0], 'contains', pair[1]), edges)
        values = {n['name'] for n in self.nodes.values() if n['kind']=='board'}
        self.assertEqual(values, {'arduino:avr:mega', 'arduino:avr:uno', 'rp2040:rp2040:rpipico', 'esp32dev'})
        self.edit({'fw/sketch.yaml': sketch.replace(':uno', ':nano')})
        self.assertIn(('bench', 'contains', 'arduino:avr:nano'), self.graph())

    def test_sdkconfig(self):
        """Roles sharing a resource are warnings, equal numbers in other namespaces are safe."""
        config = """CONFIG_IDF_TARGET="esp32c3"
CONFIG_LED_GPIO=4
CONFIG_LIGHT_PIN=04
CONFIG_SD_DMA_CHANNEL=4
CONFIG_BTN_GPIO=-1
CONFIG_FAN_GPIO=-1
CONFIG_GPS_UART_NUM=1
CONFIG_LOG_UART_PORT_NUM=1
CONFIG_PAIRING_PIN=8924
CONFIG_STA_PASSWORD="PRIVATE_MARKER"
"""
        self.start({'sdkconfig': config, 'app/sdkconfig.defaults.esp32c3': 'CONFIG_TEST_GPIO=4'})
        edges = self.graph()
        self.assertNotIn('8924', str(self.nodes))
        self.assertIn(('CONFIG_LED_GPIO', 'configures', '4'), edges)
        self.assertCountEqual([e for e in edges if e[1]=='conflicts_with'], [
            ('CONFIG_LIGHT_PIN', 'conflicts_with', 'CONFIG_LED_GPIO'),
            ('CONFIG_LOG_UART_PORT_NUM', 'conflicts_with', 'CONFIG_GPS_UART_NUM')])
        self.edit({'sdkconfig':config.replace('_PIN=04', '_PIN=05')})
        self.assertEqual(len([e for e in self.graph() if e[1]=='conflicts_with']), 1)

    def test_cubemx(self):
        """Distinct pins may still collide on one EXTI line or one DMA stream."""
        source = r"""Mcu.Name=STM32F407VGTx
Mcu.IP1=USART2
PA10.Signal=GPXTI10
PB10.Signal=GPXTI10
PA9.Signal=USART1_TX
PA9.Signal=TIM1_CH2
PB11.Signal=GPXTI11
Dma.USART1_TX.0.Instance=DMA2_Stream7
Dma.SPI1_RX.1.Instance=DMA2_Stream7
NVIC.EXTI15_10_IRQn=true\:5\:0
NVIC.USART1_IRQn=false\:0\:0
"""
        self.start({'demo.ioc': source}, '--semantic')
        edges = self.graph()
        self.assertIn(('USART1_TX', 'configures', 'PA9'), edges)
        self.assertCountEqual([e['name'] for e in self.edges if e['relation']=='conflicts_with'],
                              ['gpio:PA9','irq:10','dma:DMA2_Stream7'])
        self.assertEqual([n['name'] for n in self.nodes.values() if n['kind']=='interrupt'],['EXTI15_10_IRQn'])
        self.edit({'demo.ioc': source.replace('SPI1_RX.1.Instance=DMA2_Stream7','SPI1_RX.1.Instance=DMA1_Stream7')})
        self.assertFalse(any(e[1]=='conflicts_with' and e[0]=='SPI1_RX' for e in self.graph()))

    def test_linux_and_zephyr(self):
        """Quoted and relative includes resolve without touching the filesystem."""
        tree = '''/dts-v1/;
#include "soc.dtsi"
/ {
   led: led_0 { compatible = "gpio-leds"; gpios = <&gpio0 10 0>; };
   sensor { reset-gpios = <&gpio0 0xa GPIO_ACTIVE_HIGH>; /* &absent */ };
   // fake { gpios = <&gpio0 10 1>; };
   sub { status = "disabled"; child { gpios = <&gpio0 10 1>; }; };
   text = "&PRIVATE_MARKER";
};
'''
        base = '/ { gpio0: gpio@4000 { #gpio-cells = <2>; }; };'
        overlay = '/include/ "../soc.dtsi"\n&gpio0 { status = "okay"; };'
        self.start({'soc.dtsi': base, 'board.dts': tree, 'app/test.overlay':overlay,
                    'unrelated/soc.dtsi':base}, '--semantic')
        edges = self.graph()
        self.assertIn(('board.dts','includes','soc.dtsi'), edges)
        self.assertIn(('app/test.overlay','includes','soc.dtsi'), edges)
        self.assertIn(('gpio0','uses','gpio@4000'), edges)
        self.assertIn(('led_0','uses','gpio@4000'), edges)
        self.assertIn(('led_0','contains','gpio-leds'), edges)
        self.assertEqual([e for e in edges if e[1]=='conflicts_with'], [('sensor','conflicts_with','led_0')])
        self.edit({'soc.dtsi': None})
        self.assertFalse(any(e[1] in ('includes','uses') for e in self.graph()))

    def test_disabled_and_malformed(self):
        """Defer assignment until status is known and reject a broken source atomically."""
        tree = '''/dts-v1/;
/ {
    a { dmas = <&dma1 1>, <&dma1 3>; interrupts-extended = <&exti 4 0>; };
    b { dmas = <&dma1 3>; interrupts-extended = <&exti 4 0>; status = "disabled"; };
    c { dmas = <&dma2 3>; };
    dma1: dma@1 {};
};
'''
        self.start({'a.dts': tree})
        self.assertFalse(any(e[1]=='conflicts_with' for e in self.graph()))
        self.edit({'a.dts': tree.replace('disabled','okay')})
        self.graph()
        self.assertCountEqual([e['name'] for e in self.edges if e['relation']=='conflicts_with'],
                              ['dma:dma1.3','irq:exti.4'])
        self.edit({'a.dts': tree + '/* unterminated'})
        self.assertFalse(self.graph())
        self.assertFalse(self.nodes)

    def test_bus_and_irq(self):
        """Keep chip selects distinct by bus, ignore known wide IRQ specs."""
        tree = """/ {
    intc: irq@0 { #interrupt-cells = <2>; };
    gic: irq@1 { #interrupt-cells = <3>; };
    spi@0 {
        interrupt-parent = <&intc>;
        a { reg = <0>; interrupts = <9 1>; };
        b { reg = <0x0>; interrupts = <9 2>; };
    };
    spi@1 { c { reg = <0>; }; };
    other { spi@0 { nested { reg = <0>; }; }; };
    i2c@0 { d { reg = <0x20>; }; e { reg = <32>; }; };
    f { interrupts-extended = <&gic 0 1 2>; };
    g { interrupts-extended = <&gic 0 2 2>; };
};"""
        self.start({'tree.dtsi': tree})
        self.assertIn(('tree.dtsi', 'contains', '/'), self.graph())
        self.assertCountEqual([e['name'] for e in self.edges if e['relation']=='conflicts_with'],
                              ['spi-chip-select:spi@0.0', 'i2c-address:i2c@0.32', 'irq:intc.9'])

    def test_multiple_includes(self):
        """A label under an ambiguous include set stays unresolved until edit."""
        overlay = """#include "a.dtsi"
#include "b.dtsi"
#ifdef EXTRA
&gpio0 { status = "disabled"; };
#endif
&gpio0 { status = "okay"; };
"""
        self.start({'demo.overlay':overlay,'a.dtsi':'gpio0: gpio@0 {};','b.dtsi':'gpio0: gpio@1 {};'})
        self.assertFalse(any(e[1]=='uses' for e in self.graph()))
        self.edit({'demo.overlay':overlay.replace('#include "a.dtsi"', '')})
        self.assertEqual([e for e in self.graph() if e[1]=='uses'], [('gpio0','uses','gpio@1')])


def public_examples(folder):
    """Run opt-in external fixtures identified by the Git blob hashes in docs/boards.md."""
    probes = [
        ('platformio.ini','ab95c9bf391af93b4bcd5ce2acc51305e4927023',('env:esp-wrover-kit','contains','esp-wrover-kit')),
        ('nrf52840dk_nrf52840.dts','2cd1a34ecfaa4035e65365f4e7540e7c1e913761',('led_0','configures','gpio0.13')),
        ('sdkconfig.defaults','66e7f245b5194bea0c11cba5839d59a3ee9127cd',('CONFIG_BLINK_GPIO','configures','8')),
        ('Lich.ioc','4f8d4cd79b02991965afc321edacbe112ea5705d',('USART2_RX','configures','DMA1_Stream5')),
        ('bcm2835-rpi-b.dts','72764be75a799d2072cd4dcb7564e3f34b684b12',('hdmi','configures','gpio.46')),
    ]
    for name,expected,edge in probes:
        case = Boards()
        case.setUp()
        try:
            raw = (folder / name).read_bytes()
            blob = b'blob ' + str(len(raw)).encode() + b'\0' + raw
            case.assertEqual(sha1(blob).hexdigest(), expected, name)
            source = raw.decode()
            case.start({name:source}, '--semantic')
            case.assertIn(edge, case.graph())
            case.edit({name:'\n' + source})
            case.assertIn(edge, case.graph())
            print(name, expected, edge)
        finally:
            case.doCleanups()


if __name__=='__main__':
    kernel.CLI = sys.argv[1]
    if len(sys.argv)==3:
        public_examples(Path(sys.argv[2]))
    unittest.main(argv=sys.argv[:1])
