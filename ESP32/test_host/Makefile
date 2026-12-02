CC ?= gcc
CFLAGS ?= -std=gnu11 -O2 -Wall -Wextra -Werror -I../main

dsp_replay: dsp_replay.c ../main/csi_dsp.c ../main/csi_dsp.h
	$(CC) $(CFLAGS) -o $@ dsp_replay.c ../main/csi_dsp.c -lm

clean:
	rm -f dsp_replay

.PHONY: clean
