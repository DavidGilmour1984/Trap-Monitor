/*
================================================================================
TRAP MONITOR - ATtiny13 / ATtiny13A + DX-LR02 LoRa
================================================================================

BEHAVIOUR
---------
  1. Battery connected  -> radio stays on for the first 30 seconds and
                           sends a message every 10 s (at 0, 10, 20, 30 s)
                           to show it is working
  2. Then               -> radio off, sends once every 6 hours, forever

  After the start-up burst the radio is powered only while sending, and the
  chip sleeps between sends.

  The first message after power-on reports battery 0 (no reading yet);
  the later start-up messages carry real battery readings.

MESSAGE FORMAT
--------------
  <state><battery ADC>\r\n     e.g.  S761   or   T758

  state        S = safe (input open)       T = triggered (input closed)
  battery ADC  lowest reading taken while the radio was transmitting
               on the previous send (0 on the first send after power-on)

  Start-up messages are sent as 1 copy each.
  6-hourly messages are sent as 4 copies, 2 s apart, to improve the chance
  of reception. The receiver ignores the repeat copies.

PINOUT (8-pin DIP / SOIC)
-------------------------
  1 PB5  RESET (10k pull-up)        5 PB0  unused (pulled up)
  2 PB3  UART TX -> DX-LR02 RXD     6 PB1  radio power (HIGH = on, low-side MOSFET)
  3 PB4  trap input (to GND)        7 PB2  ADC1 battery divider
  4 GND                             8 VCC  3V3

SERIAL: 9600 baud, 8 data bits, no parity, 2 stop bits sent
        (receiver set to 1 stop bit reads this fine; the extra stop bit
        gives margin for clock error)

TUNING
------
  STARTUP_SENDS       messages in the start-up burst           (4 = 0,10,20,30 s)
  STARTUP_GAP_MS      gap between start-up messages            (10000 ms)
  NORMAL_WDT_CYCLES   check-in interval, 8 s per cycle         (2700 = ~6 h)
                      e.g. 450 = ~1 h, 5400 = ~12 h, 10800 = ~24 h
  COPIES              copies per 6-hourly message              (4)
  COPY_GAP_MS         gap between copies                       (2000 ms)
  RADIO_BOOT_MS       radio start-up time                      (5000 ms)
  POST_TX_MS          hold after last copy before power-off    (3000 ms)
  OSCCAL_TRIM         clock trim if characters arrive garbled  (0)

The start-up burst is timed by the CPU clock and is close to exact.
The 6-hour interval uses the watchdog timer, which is accurate to about
+/-10%, so it may run between roughly 5.4 and 6.6 hours.

================================================================================
*/

// ================= TARGET: ATtiny13 / ATtiny13A =================
// Default fuse clock 9.6 MHz / 8 = 1.2 MHz

#ifndef F_CPU
#define F_CPU 1200000UL
#endif

#include <avr/io.h>
#include <avr/interrupt.h>
#include <avr/sleep.h>
#include <avr/wdt.h>
#include <util/delay.h>
#include <util/atomic.h>

#ifndef WDIE
#define WDIE 6
#endif

// ATtiny13A has a power reduction register, the original ATtiny13 does not
#if defined(PRR)
#define ADC_POWER_ON()   (PRR &= ~(1 << PRADC))
#define ADC_POWER_OFF()  (PRR |=  (1 << PRADC))
#define TIMER0_OFF()     (PRR |=  (1 << PRTIM0))
#else
#define ADC_POWER_ON()
#define ADC_POWER_OFF()
#define TIMER0_OFF()
#endif

// ================= PINS =================
#define TX_PIN     PB3
#define RADIO_PWR  PB1
#define TRAP_PIN   PB4
#define VBAT_ADC   1          // ADC1 = PB2

// ================= TIMING =================
#define STARTUP_SENDS       4        // sends at 0, 10, 20, 30 s
#define STARTUP_GAP_MS      10000    // 10 s between start-up sends
#define NORMAL_WDT_CYCLES   2700     // 8 s watchdog x 2700 = 6 h

#define COPIES              4        // spread over 6 s; receiver de-duplicates within 8 s
#define COPY_GAP_MS         2000
#define POST_TX_MS          3000     // radio stays on 3 s after the last copy so it finishes sending
#define RADIO_BOOT_MS       5000     // radio fully started before the first byte
#define ADC_SETTLE_MS       5
#define TRAP_DEBOUNCE       5        // matching reads required, 1 ms apart

#define OSCCAL_TRIM         0

// Watchdog prescaler settings
#define WDT_8S   ((1 << WDP3) | (1 << WDP0))

// ================= UART TIMING =================
#define BAUD           9600UL
#define BIT_CYCLES     ((F_CPU + BAUD / 2) / BAUD)
#define TX_LOOP_CYCLES 11     // measured from compiled code: 9-12 cycles per bit outside the delay

// ================= GLOBALS =================
volatile uint16_t wdtCounter = 0;

uint16_t lowestLoadedADC = 0;
uint8_t firstTransmission = 1;

// ================= WATCHDOG =================
ISR(WDT_vect) {
    wdtCounter++;
}

void setupWatchdog(uint8_t prescaler) {

    cli();

    wdt_reset();

    MCUSR &= ~(1 << WDRF);

    WDTCR |= (1 << WDCE) | (1 << WDE);

    // Interrupt mode only, no reset
    WDTCR = (1 << WDIE) | prescaler;

    wdtCounter = 0;

    sei();
}

// ================= SLEEP =================
void goToSleep() {

    set_sleep_mode(SLEEP_MODE_PWR_DOWN);

    sleep_enable();

    sleep_cpu();

    sleep_disable();
}

// Sleep until the watchdog has fired 'cycles' times
void sleepCycles(uint16_t cycles) {

    while (1) {

        uint8_t done = 0;

        ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
            if (wdtCounter >= cycles) {
                wdtCounter = 0;
                done = 1;
            }
        }

        if (done) return;

        goToSleep();
    }
}

// ================= UART (CYCLE-TIMED) =================
// 11-bit frame: start bit, 8 data bits LSB first, 2 stop bits
void txByte(uint8_t b) {

    uint16_t frame = ((uint16_t)b << 1) | 0x600;

    uint8_t sreg = SREG;
    cli();

    for (uint8_t i = 0; i < 11; i++) {

        if (frame & 1) PORTB |= (1 << TX_PIN);
        else           PORTB &= ~(1 << TX_PIN);

        frame >>= 1;

        __builtin_avr_delay_cycles(BIT_CYCLES - TX_LOOP_CYCLES);
    }

    SREG = sreg;
}

void txInt(uint16_t val) {

    char buf[6];

    uint8_t i = 0;

    do {

        buf[i++] = '0' + (val % 10);

        val /= 10;

    } while (val > 0);

    while (i--) txByte(buf[i]);
}

// ================= DELAY =================
void delayMs(uint16_t ms) {

    while (ms--) _delay_ms(1);
}

// ================= ADC =================
uint16_t readADC() {

    ADCSRA |= (1 << ADSC);

    while (ADCSRA & (1 << ADSC));

    return ADC;
}

void adcOn() {

    ADC_POWER_ON();

    ADMUX = (1 << REFS0) | VBAT_ADC;

    ADCSRA = (1 << ADEN) | (1 << ADPS1) | (1 << ADPS0);

    delayMs(ADC_SETTLE_MS);

    // Discard first conversion after enabling
    readADC();
}

void adcOff() {

    ADCSRA = 0;

    ADC_POWER_OFF();
}

// ================= SAMPLE FOR A FIXED TIME =================
void sampleLowest(uint16_t ms, uint16_t *lowest) {

    for (uint16_t d = 0; d < ms; d++) {

        uint16_t adc = readADC();

        if (adc < *lowest) {
            *lowest = adc;
        }

        _delay_ms(1);
    }
}

// ================= TRAP INPUT (DEBOUNCED) =================
// Returns 1 = triggered (input closed to GND), 0 = safe (input open)
uint8_t readTrap() {

    uint8_t last = (PINB & (1 << TRAP_PIN)) ? 0 : 1;
    uint8_t stable = 0;

    while (stable < TRAP_DEBOUNCE) {

        _delay_ms(1);

        uint8_t now = (PINB & (1 << TRAP_PIN)) ? 0 : 1;

        if (now == last) {
            stable++;
        } else {
            last = now;
            stable = 0;
        }
    }

    return last;
}

// ================= SEND =================
// copies       number of copies of the message to send
// switchRadio  1 = power the radio up for this send and off afterwards
//              0 = radio is already on (start-up burst), leave it on
void sendData(uint8_t copies, uint8_t switchRadio) {

    uint8_t trap = readTrap();

    // ===== POWER RADIO =====
    if (switchRadio) {

        PORTB |= (1 << RADIO_PWR);

        delayMs(RADIO_BOOT_MS);
    }

    // ===== ADC ON FOR LOAD SAMPLING =====
    adcOn();

    uint16_t currentLowest = 1023;

    for (uint8_t i = 0; i < copies; i++) {

        // ===== STATUS CHARACTER =====
        txByte(trap ? 'T' : 'S');

        // ===== PREVIOUS LOWEST ADC =====
        txInt(firstTransmission ? 0 : lowestLoadedADC);

        txByte('\r');
        txByte('\n');

        // ===== SAMPLE ADC BETWEEN COPIES =====
        if (i < copies - 1) {
            sampleLowest(COPY_GAP_MS, &currentLowest);
        }
    }

    // ===== HOLD UNTIL LAST PACKET IS ON AIR =====
    sampleLowest(POST_TX_MS, &currentLowest);

    // ===== ADC OFF =====
    adcOff();

    // ===== POWER RADIO OFF =====
    // TX stays HIGH: the radio's VCC remains at 3V3 when its ground is
    // switched off, so a HIGH TX line keeps zero volts across its RX pin
    if (switchRadio) {

        PORTB &= ~(1 << RADIO_PWR);
    }

    // ===== SAVE LOWEST ADC FOR NEXT TRANSMISSION =====
    lowestLoadedADC = currentLowest;

    firstTransmission = 0;
}

// ================= SETUP =================
void setup() {

    // ===== CLOCK TRIM FOR UART ACCURACY =====
    OSCCAL = (uint8_t)(OSCCAL + OSCCAL_TRIM);

    // ===== UNUSED PERIPHERALS OFF =====
    TIMER0_OFF();
    ACSR = (1 << ACD);     // analog comparator off
    DIDR0 = (1 << ADC1D);  // digital input off on the battery ADC pin
    adcOff();

    // ===== UART TX (ALWAYS IDLES HIGH) =====
    DDRB |= (1 << TX_PIN);

    PORTB |= (1 << TX_PIN);

    // ===== RADIO POWER (OFF) =====
    DDRB |= (1 << RADIO_PWR);

    PORTB &= ~(1 << RADIO_PWR);

    // ===== TRAP INPUT WITH PULL-UP =====
    DDRB &= ~(1 << TRAP_PIN);

    PORTB |= (1 << TRAP_PIN);

    // ===== UNUSED PINS PULLED UP TO STOP FLOATING =====
    DDRB &= ~((1 << PB0) | (1 << PB5));

    PORTB |= (1 << PB0) | (1 << PB5);

    // ===== LET PULL-UP SETTLE =====
    delayMs(10);
}

// ================= MAIN =================
int main(void) {

    setup();

    // ===== START-UP BURST: RADIO ON FOR 30 s, A MESSAGE EVERY 10 s =====
    PORTB |= (1 << RADIO_PWR);

    delayMs(RADIO_BOOT_MS);

    for (uint8_t i = 0; i < STARTUP_SENDS; i++) {

        sendData(1, 0);     // takes about POST_TX_MS

        if (i < STARTUP_SENDS - 1) {
            delayMs(STARTUP_GAP_MS - POST_TX_MS - 20);
        }
    }

    PORTB &= ~(1 << RADIO_PWR);

    // ===== WATCHDOG STARTED ONCE, HERE, AND NEVER CHANGED =====
    setupWatchdog(WDT_8S);

    // ===== THEN EVERY 6 HOURS =====
    while (1) {

        sleepCycles(NORMAL_WDT_CYCLES);

        sendData(COPIES, 1);
    }
}
