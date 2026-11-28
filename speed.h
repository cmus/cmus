#ifndef SPEED_H
#define SPEED_H

#include <stdint.h>

struct speed_stretcher;

struct speed_stretcher *speed_stretcher_new(int channels, int rate, int bits);
void speed_stretcher_free(struct speed_stretcher *s);

/*
 * Process audio data. 
 * Returns number of frames written to output.
 * consumed is the number of frames consumed from input.
 */
int speed_stretcher_process(struct speed_stretcher *s, double speed, 
                             const void *input, int nr_input,
                             void *output, int nr_output,
                             int *consumed);

#endif
