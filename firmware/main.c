#include <avr/io.h>
#include <avr/interrupt.h>
#include <avr/wdt.h>
#include <util/atomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "config.h"
#include "motor.h"
#include "smc3.h"

_Static_assert(F_CPU / 64 / CONTROL_HZ - 1 <= 255, "CONTROL_HZ too low for Timer2 /64");
_Static_assert(TARGET_RETURN_STEP >= 1, "TARGET_RETURN_SPEED_DEG_S rounds to 0 per tick");

// ---- Encoders ----

static volatile int32_t enc_count[AXIS_COUNT];

#if ENCODER_ENABLED

// x2 decoding: interrupt on every edge of channel A, channel B gives direction.
// Channel A on PORTD (INT0/INT1), channel B on PORTC.
// TODO: confirm sign on the rig (swap B wires or flip here).
ISR(INT0_vect)
{
    bool a = PIND & _BV(ENC0_A_BIT);
    bool b = PINC & _BV(ENC0_B_BIT);
    enc_count[0] += (a == b) ? 1 : -1;
}

ISR(INT1_vect)
{
    bool a = PIND & _BV(ENC1_A_BIT);
    bool b = PINC & _BV(ENC1_B_BIT);
    enc_count[1] += (a == b) ? 1 : -1;
}

static void encoder_init(void)
{
    // Pull-ups for open-collector encoders.
    uint8_t mask_a = _BV(ENC0_A_BIT) | _BV(ENC1_A_BIT);
    DDRD &= ~mask_a;
    PORTD |= mask_a;

    uint8_t mask_b = _BV(ENC0_B_BIT) | _BV(ENC1_B_BIT);
    DDRC &= ~mask_b;
    PORTC |= mask_b;

    EICRA = _BV(ISC00) | _BV(ISC10); // any edge
    EIMSK = _BV(INT0) | _BV(INT1);
}
#else
#warning "ENCODER_ENABLED is 0: Auto keeps the motors off"
#endif

static int32_t encoder_read(uint8_t axis)
{
    int32_t v;
    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) { v = enc_count[axis]; }
    return v;
}

static void encoder_zero(uint8_t axis)
{
    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) { enc_count[axis] = 0; }
}

// ---- Serial: SMC3 frames from FlyPT Mover ----

static volatile uint16_t target_raw[AXIS_COUNT];
static volatile bool frame_received;
static volatile uint16_t frame_count; // wraps, only differences are used

ISR(USART_RX_vect)
{
    static Smc3Parser parser;

    if (smc3_feed(&parser, UDR0)) {
        target_raw[parser.axis] = parser.value;
        frame_received = true;
        frame_count++;
    }
}

static void uart_init(void)
{
    UCSR0A = _BV(U2X0);
    UBRR0 = F_CPU / 8 / SERIAL_BAUD - 1;
    UCSR0B = _BV(RXEN0) | _BV(RXCIE0) | (DEBUG_TX_ENABLED ? _BV(TXEN0) : 0);
    UCSR0C = _BV(UCSZ01) | _BV(UCSZ00); // 8N1
}

static uint16_t frame_count_read(void)
{
    uint16_t v;
    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) { v = frame_count; }
    return v;
}

static uint16_t target_raw_read(uint8_t axis)
{
    uint16_t v;
    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) { v = target_raw[axis]; }
    return v;
}

// ---- Debug output (TX) ----
//
// Text lines: one letter, then " key=value" pairs, then '\n'.
//   B wdt=0 enc=0
//       once at boot. wdt=1: the previous run ended in a watchdog reset.
//   S st=D,D hoa=A,O en=1 rearm=1,0 pos=0,0 cmd=0,0 a=32767 b=32767
//     rx=40 to=0 is=0,0,0,0 load=12 ovr=0 drop=0
//       STATUS_HZ times a second, one line. Pairs are axis 0,1.
//       st:    D disabled, H homing, R running, F fault
//       hoa:   A auto, H hand, O off, ? both inputs active
//       en:    driver enable output (D11)
//       pos:   encoder counts, cmd: speed-limited target in counts
//       a, b:  last raw SMC3 targets; rx: frames since the last S line
//       to:    serial timeout, returning to center
//       is:    raw current sense ADC, axis 0 a,b, axis 1 a,b
//       load:  longest loop pass since the last S line, % of a tick
//       ovr:   ticks missed since the last S line
//       drop:  lines dropped because the TX buffer was full
//   F ax=0 why=lag pos=.. cmd=..
//       when an axis faults. why: travel (overtravel) or lag (follow error).
//
// A line that does not fit in the TX buffer is dropped whole; the loop
// never waits for TX. The S line is built in the idle time between ticks
// (see Status), so it never delays a control tick.

static uint8_t tx_dropped;

#if DEBUG_TX_ENABLED
#define TX_BUF_SIZE 256 // uint8_t indices wrap on their own

static volatile char tx_buf[TX_BUF_SIZE];
static volatile uint8_t tx_head; // written only by main
static volatile uint8_t tx_tail; // written only by the UDRE ISR

ISR(USART_UDRE_vect)
{
    uint8_t tail = tx_tail;
    if (tail == tx_head) {
        UCSR0B &= ~_BV(UDRIE0);
        return;
    }
    UDR0 = tx_buf[tail];
    tx_tail = tail + 1;
}
#endif

typedef struct {
    char s[160];
    uint8_t len;
} Line;

// Keeps the last byte free for the '\n' tx_line adds.
static void line_char(Line *l, char c)
{
    if (l->len < sizeof l->s - 1) l->s[l->len++] = c;
}

static void line_str(Line *l, const char *str)
{
    while (*str) line_char(l, *str++);
}

// Subtracts powers of ten instead of dividing: a 32 bit division costs
// ~40 us on the AVR, and a status line has ~25 numbers.
static void line_i32(Line *l, int32_t v)
{
    static const uint32_t pow10[] = {
        1000000000UL, 100000000UL, 10000000UL, 1000000UL, 100000UL,
        10000UL, 1000UL, 100UL, 10UL, 1UL,
    };

    uint32_t u = (uint32_t)v;
    if (v < 0) {
        line_char(l, '-');
        u = 0UL - u;
    }

    bool started = false;
    for (uint8_t i = 0; i < sizeof pow10 / sizeof pow10[0]; i++) {
        char digit = '0';
        while (u >= pow10[i]) {
            u -= pow10[i];
            digit++;
        }
        if (digit != '0' || started || i == 9) {
            line_char(l, digit);
            started = true;
        }
    }
}

static void line_kv(Line *l, const char *key, int32_t v)
{
    line_str(l, key);
    line_i32(l, v);
}

static void line_pair(Line *l, const char *key, int32_t a, int32_t b)
{
    line_kv(l, key, a);
    line_char(l, ',');
    line_i32(l, b);
}

static void tx_line(Line *l)
{
#if DEBUG_TX_ENABLED
    l->s[l->len++] = '\n';

    uint8_t head = tx_head;
    uint8_t free = (uint8_t)(tx_tail - head - 1);
    if (l->len > free) {
        if (tx_dropped < UINT8_MAX) tx_dropped++;
        return;
    }
    for (uint8_t i = 0; i < l->len; i++) tx_buf[head++] = l->s[i];
    tx_head = head;

    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) { UCSR0B |= _BV(UDRIE0); }
#else
    (void)l;
#endif
}

// Snapshot for one S line. The control tick fills it in (cheap copies) and
// sets field = 1; the idle loop then calls status_step, which appends one
// field per call, so a pending tick waits for at most one or two numbers.
typedef struct {
    uint8_t field; // next field to append, 0 = no line pending
    Line line;
    char st[AXIS_COUNT];
    char hoa[AXIS_COUNT];
    bool en;
    bool rearm[AXIS_COUNT];
    int32_t pos[AXIS_COUNT];
    int32_t cmd[AXIS_COUNT];
    uint16_t a, b;
    uint16_t rx;
    bool to;
    uint16_t is[AXIS_COUNT * 2];
    uint8_t load, ovr, drop;
} Status;

static void status_step(Status *st)
{
    Line *l = &st->line;
    switch (st->field++) {
    case 1:
        line_str(l, "S st=");
        line_char(l, st->st[0]);
        line_char(l, ',');
        line_char(l, st->st[1]);
        break;
    case 2:
        line_str(l, " hoa=");
        line_char(l, st->hoa[0]);
        line_char(l, ',');
        line_char(l, st->hoa[1]);
        break;
    case 3: line_kv(l, " en=", st->en); break;
    case 4: line_pair(l, " rearm=", st->rearm[0], st->rearm[1]); break;
    case 5: line_pair(l, " pos=", st->pos[0], st->pos[1]); break;
    case 6: line_pair(l, " cmd=", st->cmd[0], st->cmd[1]); break;
    case 7: line_kv(l, " a=", st->a); break;
    case 8: line_kv(l, " b=", st->b); break;
    case 9: line_kv(l, " rx=", st->rx); break;
    case 10: line_kv(l, " to=", st->to); break;
    case 11: line_pair(l, " is=", st->is[0], st->is[1]); break;
    case 12: line_pair(l, ",", st->is[2], st->is[3]); break;
    case 13: line_kv(l, " load=", st->load); break;
    case 14: line_kv(l, " ovr=", st->ovr); break;
    case 15: line_kv(l, " drop=", st->drop); break;
    default:
        tx_line(l);
        st->field = 0;
        break;
    }
}

// 0..TARGET_RAW_MAX -> -AXIS_HALF_TRAVEL_COUNTS..+AXIS_HALF_TRAVEL_COUNTS
static int32_t raw_to_counts(uint16_t raw)
{
    return (int32_t)((int64_t)raw * 2 * AXIS_HALF_TRAVEL_COUNTS / TARGET_RAW_MAX)
        - AXIS_HALF_TRAVEL_COUNTS;
}

// ---- Target speed limit ----

// Moves *cmd toward goal by at most step. Both in 1/256 counts.
static void slew_toward(int32_t *cmd, int32_t goal, int32_t step)
{
    int32_t d = goal - *cmd;
    if (d > step) d = step;
    if (d < -step) d = -step;
    *cmd += d;
}

#define TO_FRAC(counts) ((int32_t)(counts) * (1L << TARGET_FRAC_BITS))
#define FROM_FRAC(frac) ((frac) / (1L << TARGET_FRAC_BITS))

// ---- Control tick (Timer2, CONTROL_HZ) ----

static volatile bool tick;

ISR(TIMER2_COMPA_vect)
{
    tick = true;
}

static void tick_init(void)
{
    TCCR2A = _BV(WGM21); // CTC
    TCCR2B = _BV(CS22);  // /64
    OCR2A = F_CPU / 64 / CONTROL_HZ - 1;
    TIMSK2 = _BV(OCIE2A);
}

// ---- PID ----

// D acts on the measured position, not on the error. Mover targets arrive
// slower than CONTROL_HZ, so the error steps on every frame and a D on the
// error would spike each time. D on position only brakes motion.
typedef struct {
    float integral;
    int32_t prev_pos;
} Pid;

// Call when the axis starts running, so the first D step sees no jump.
static void pid_reset(Pid *pid, int32_t pos)
{
    pid->integral = 0.0f;
    pid->prev_pos = pos;
}

static int16_t pid_step(Pid *pid, int32_t error, int32_t pos)
{
    const float dt = 1.0f / CONTROL_HZ;

    pid->integral += (float)error * dt;
    if (pid->integral > PID_I_LIMIT) pid->integral = PID_I_LIMIT;
    if (pid->integral < -PID_I_LIMIT) pid->integral = -PID_I_LIMIT;

    float derivative = -(float)(pos - pid->prev_pos) / dt;
    pid->prev_pos = pos;

    float out = PID_KP * error + PID_KI * pid->integral + PID_KD * derivative;
    if (out > MOTOR_DUTY_MAX) out = MOTOR_DUTY_MAX;
    if (out < -MOTOR_DUTY_MAX) out = -MOTOR_DUTY_MAX;
    return (int16_t)out;
}

// ---- Panel: HOA selector per axis, driver power ----

static void panel_init(void)
{
    AXIS0_AUTO_DDR &= ~_BV(AXIS0_AUTO_BIT);
    AXIS0_AUTO_PORT |= _BV(AXIS0_AUTO_BIT);
    AXIS0_HAND_DDR &= ~_BV(AXIS0_HAND_BIT);
    AXIS0_HAND_PORT |= _BV(AXIS0_HAND_BIT);
    AXIS1_AUTO_DDR &= ~_BV(AXIS1_AUTO_BIT);
    AXIS1_AUTO_PORT |= _BV(AXIS1_AUTO_BIT);
    AXIS1_HAND_DDR &= ~_BV(AXIS1_HAND_BIT);
    AXIS1_HAND_PORT |= _BV(AXIS1_HAND_BIT);
}

// 'A' auto, 'H' hand, 'O' off. Both inputs active is not a valid selector
// position: '?', which counts as neither Auto nor Hand.
static char axis_selector(uint8_t axis)
{
    bool is_auto, is_hand;
    if (axis == 0) {
        is_auto = !(AXIS0_AUTO_PIN & _BV(AXIS0_AUTO_BIT));
        is_hand = !(AXIS0_HAND_PIN & _BV(AXIS0_HAND_BIT));
    } else {
        is_auto = !(AXIS1_AUTO_PIN & _BV(AXIS1_AUTO_BIT));
        is_hand = !(AXIS1_HAND_PIN & _BV(AXIS1_HAND_BIT));
    }
    if (is_auto && is_hand) return '?';
    if (is_auto) return 'A';
    if (is_hand) return 'H';
    return 'O';
}

// ---- Watchdog ----

// Optiboot 4.4 clears MCUSR and drops its value before jumping to the app,
// so MCUSR cannot tell a watchdog reset. Instead the watchdog runs in
// interrupt + reset mode: the first timeout (64 ms) runs WDT_vect, which
// cuts the motors (PWM and driver enable) and leaves a mark in .noinit RAM; the next one resets.
// RAM survives that reset, so the mark is still there at boot. If the hang
// had interrupts disabled, WDT_vect never runs and the reset has no mark.
#define WDT_MARK 0x57A11ED5UL

static uint32_t wdt_mark __attribute__((section(".noinit")));

// True when the previous run ended in a watchdog reset.
static bool boot_after_wdt;

ISR(WDT_vect)
{
    motor_off_all();
    motor_driver_enable(false);
    wdt_mark = WDT_MARK;
}

// Must run with interrupts disabled: WDCE opens a 4 cycle window.
static void watchdog_init(void)
{
    boot_after_wdt = wdt_mark == WDT_MARK;
    wdt_mark = 0;

    wdt_reset();
    WDTCSR = _BV(WDCE) | _BV(WDE);
    WDTCSR = _BV(WDIE) | _BV(WDE) | _BV(WDP1); // 64 ms
}

// ---- Status LED ----

// Highest priority first; the worst axis decides. Running = steady on.
typedef enum {
    LED_FAULT,
    LED_RETURNING,
    LED_HOMING,
    LED_RUNNING,
    LED_IDLE,
} LedMode;

#define MS_TO_TICKS(ms) ((uint16_t)((ms) * CONTROL_HZ / 1000))

static void led_init(void)
{
    LED_PORT &= ~_BV(LED_BIT);
    LED_DDR |= _BV(LED_BIT);
}

// Call once per tick. A change of mode (or of the fault pulse count)
// restarts the pattern from its beginning.
static void led_update(LedMode mode, uint8_t fault_pulses)
{
    static LedMode last_mode = LED_IDLE;
    static uint8_t last_pulses;
    static uint16_t t;

    if (mode != last_mode || fault_pulses != last_pulses) {
        last_mode = mode;
        last_pulses = fault_pulses;
        t = 0;
    }

    const uint16_t pulse = MS_TO_TICKS(LED_FAULT_PULSE_MS);
    uint16_t period;
    bool on;
    switch (mode) {
    case LED_FAULT:
        period = fault_pulses * 2 * pulse + MS_TO_TICKS(LED_FAULT_PAUSE_MS);
        on = t < fault_pulses * 2 * pulse && (t / pulse) % 2 == 0;
        break;
    case LED_RETURNING:
        period = MS_TO_TICKS(LED_RETURN_PERIOD_MS);
        on = t < period / 2;
        break;
    case LED_HOMING:
        period = MS_TO_TICKS(LED_HOMING_PERIOD_MS);
        on = t < period / 2;
        break;
    case LED_RUNNING:
        period = 1;
        on = true;
        break;
    default:
        period = MS_TO_TICKS(LED_IDLE_PERIOD_MS);
        on = t < MS_TO_TICKS(LED_IDLE_ON_MS);
        break;
    }

    if (++t >= period) t = 0;

    if (on) LED_PORT |= _BV(LED_BIT);
    else LED_PORT &= ~_BV(LED_BIT);
}

// ---- Main ----

typedef enum {
    AXIS_DISABLED, // not in Auto or no driver power: PWM 0
    AXIS_HOMING,
    AXIS_RUNNING,
    AXIS_FAULT,    // latched until the axis leaves Auto, also across e-stop
} AxisState;

// Indexed by AxisState, for the status line.
static const char state_char[] = "DHRF";

int main(void)
{
    MCUSR = 0;
    wdt_disable();

    for (uint8_t i = 0; i < AXIS_COUNT; i++) target_raw[i] = TARGET_RAW_MAX / 2;

    motor_init();
    motor_off_all();
#if ENCODER_ENABLED
    encoder_init();
#endif
    uart_init();
    tick_init();
    panel_init();
    led_init();

    watchdog_init();
    sei();

    if (DEBUG_TX_ENABLED) {
        Line l = {.len = 0};
        line_kv(&l, "B wdt=", boot_after_wdt);
        line_kv(&l, " enc=", ENCODER_ENABLED);
        tx_line(&l);
    }

    AxisState state[AXIS_COUNT] = {AXIS_DISABLED, AXIS_DISABLED};
    bool homed[AXIS_COUNT] = {false, false};
    // Set at boot: an axis whose selector is already in Auto waits until it
    // leaves Auto and comes back, so powering up never starts motion.
    // The Nano cannot see the e-stop (it acts on the enable line), so
    // releasing the e-stop does not set this.
    bool rearm_needed[AXIS_COUNT] = {true, true};
    // Speed-limited target the PID follows, 1/256 counts. Starts at the
    // current position whenever the axis starts running.
    int32_t target_cmd[AXIS_COUNT];
    uint16_t frame_age_ticks = 0;
    Pid pid[AXIS_COUNT];

    Status status = {.field = 0};
    uint16_t status_ticks = 0;
    uint16_t status_frame_count = 0;
    uint8_t load_max = 0; // Timer2 counts
    uint8_t overruns = 0;

    for (;;) {
        while (!tick) {
            if (DEBUG_TX_ENABLED && status.field) status_step(&status);
        }
        tick = false;
        wdt_reset();
        motor_sense_poll();

        if (frame_received) {
            frame_received = false;
            frame_age_ticks = 0;
        } else if (frame_age_ticks < UINT16_MAX) {
            frame_age_ticks++;
        }

        bool timed_out = frame_age_ticks > SERIAL_TIMEOUT_MS * CONTROL_HZ / 1000;

        // Drivers enabled while any selector is in Auto or Hand, so Off on
        // both cuts them in hardware. One enable for both drivers: a fault
        // on one axis stops it with PWM 0, not here.
        bool enable = false;
        for (uint8_t i = 0; i < AXIS_COUNT; i++) {
            char sel = axis_selector(i);
            if (sel == 'A' || sel == 'H') enable = true;
        }
        motor_driver_enable(enable);

        for (uint8_t i = 0; i < AXIS_COUNT; i++) {
            bool is_auto = axis_selector(i) == 'A';
            if (!is_auto) rearm_needed[i] = false;

            if (!ENCODER_ENABLED || !is_auto || rearm_needed[i]) {
                if (!is_auto || state[i] != AXIS_FAULT) state[i] = AXIS_DISABLED;
                motor_set(i, 0);
                continue;
            }

            switch (state[i]) {
            case AXIS_DISABLED:
                if (homed[i]) {
                    int32_t pos = encoder_read(i);
                    pid_reset(&pid[i], pos);
                    target_cmd[i] = TO_FRAC(pos);
                    state[i] = AXIS_RUNNING;
                } else {
                    state[i] = AXIS_HOMING;
                }
                break;

            case AXIS_HOMING:
                // TODO: the pinout has no home switches, so this needs an
                //       absolute encoder (issue #6). Until then the position
                //       at the first Auto is taken as center.
                encoder_zero(i);
                homed[i] = true;
                pid_reset(&pid[i], 0);
                target_cmd[i] = 0;
                state[i] = AXIS_RUNNING;
                break;

            case AXIS_RUNNING: {
                int32_t pos = encoder_read(i);
                if (timed_out) {
                    slew_toward(&target_cmd[i], 0, TARGET_RETURN_STEP);
                } else {
                    int32_t goal = raw_to_counts(target_raw_read(i));
                    slew_toward(&target_cmd[i], TO_FRAC(goal), TARGET_MAX_STEP);
                }
                int32_t error = FROM_FRAC(target_cmd[i]) - pos;

                bool overtravel = pos > AXIS_HALF_TRAVEL_COUNTS + OVERTRAVEL_FAULT_COUNTS
                    || pos < -AXIS_HALF_TRAVEL_COUNTS - OVERTRAVEL_FAULT_COUNTS;
                bool lagging = error > FOLLOW_ERROR_FAULT_COUNTS
                    || error < -FOLLOW_ERROR_FAULT_COUNTS;
                if (overtravel || lagging) {
                    state[i] = AXIS_FAULT;
                    motor_set(i, 0);
                    if (DEBUG_TX_ENABLED) {
                        Line l = {.len = 0};
                        line_kv(&l, "F ax=", i);
                        line_str(&l, overtravel ? " why=travel" : " why=lag");
                        line_kv(&l, " pos=", pos);
                        line_kv(&l, " cmd=", FROM_FRAC(target_cmd[i]));
                        tx_line(&l);
                    }
                    break;
                }

                motor_set(i, pid_step(&pid[i], error, pos));
                break;
            }

            case AXIS_FAULT:
                motor_set(i, 0);
                break;
            }
        }

        uint8_t fault_pulses = 0;
        bool any_homing = false, any_running = false;
        for (uint8_t i = 0; i < AXIS_COUNT; i++) {
            if (state[i] == AXIS_FAULT) fault_pulses |= 1 << i; // 1, 2 or 3
            if (state[i] == AXIS_HOMING) any_homing = true;
            if (state[i] == AXIS_RUNNING) any_running = true;
        }
        led_update(fault_pulses ? LED_FAULT
                   : any_running && timed_out ? LED_RETURNING
                   : any_homing ? LED_HOMING
                   : any_running ? LED_RUNNING
                   : LED_IDLE,
                   fault_pulses);

        // A line still being built (should not happen at STATUS_HZ) just
        // delays this snapshot to the next tick.
        if (DEBUG_TX_ENABLED && ++status_ticks >= CONTROL_HZ / STATUS_HZ && !status.field) {
            status_ticks = 0;
            uint16_t frames = frame_count_read();

            for (uint8_t i = 0; i < AXIS_COUNT; i++) {
                status.st[i] = state_char[state[i]];
                status.hoa[i] = axis_selector(i);
                status.rearm[i] = rearm_needed[i];
                status.pos[i] = encoder_read(i);
                status.cmd[i] = state[i] == AXIS_RUNNING ? FROM_FRAC(target_cmd[i]) : 0;
                status.is[i * 2] = motor_sense_read(i, 0);
                status.is[i * 2 + 1] = motor_sense_read(i, 1);
            }
            status.en = enable;
            status.a = target_raw_read(0);
            status.b = target_raw_read(1);
            status.rx = frames - status_frame_count;
            status.to = timed_out;
            status.load = (uint16_t)load_max * 100 / (OCR2A + 1);
            status.ovr = overruns;
            status.drop = tx_dropped;
            status.line.len = 0;
            status.field = 1;

            status_frame_count = frames;
            load_max = 0;
            overruns = 0;
            tx_dropped = 0;
        }

        // Loop pass length. A tick already pending here means the pass took
        // longer than one tick and the tick it covers is lost.
        uint8_t t = TCNT2;
        if (tick) {
            if (overruns < UINT8_MAX) overruns++;
        } else if (t > load_max) {
            load_max = t;
        }
    }
}
