#ifndef MOTOR_H
#define MOTOR_H

#include <stdbool.h>
#include <stdint.h>

// BTS7960 per motor: RPWM and LPWM both on PWM pins (Timer0 + Timer1, see
// docs/PINOUT.md). Positive duty drives one PWM input, negative the other;
// the idle one stays 0.

void motor_init(void);

// duty in [-MOTOR_DUTY_MAX, MOTOR_DUTY_MAX], sign selects direction.
void motor_set(uint8_t axis, int16_t duty);

// Both PWM inputs 0 on all axes.
void motor_off_all(void);

// Drives the shared enable pin of both drivers (D11). Low after motor_init.
void motor_driver_enable(bool on);

// Current sense (BTS7960 R_IS/L_IS). One ADC channel per call, round robin,
// never waits for a conversion: call once per control tick. With 4 channels
// each value is at most 4 ticks old.
void motor_sense_poll(void);

// Last raw ADC value (0..1023) of side 0 (a) or 1 (b) of the axis.
uint16_t motor_sense_read(uint8_t axis, uint8_t side);

#endif
