# SPDX-License-Identifier: MIT
CC ?= gcc
CROSS_CC ?= aarch64-linux-gnu-gcc
CFLAGS = -std=gnu11 -O3 -Wall -Wextra -Werror
LDFLAGS = -ldl -lpthread -lm

SRCS = main.c av1_filters_ref.c gles_compute.c

.PHONY: all host aarch64 test clean

all: host aarch64

host: av1_gpu_bench_host

av1_gpu_bench_host: $(SRCS) av1_filters_ref.h gles_compute.h
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDFLAGS)

aarch64: av1_gpu_bench_aarch64

av1_gpu_bench_aarch64: $(SRCS) av1_filters_ref.h gles_compute.h
	$(CROSS_CC) $(CFLAGS) -march=armv8-a -o $@ $(SRCS) $(LDFLAGS)

test: av1_gpu_bench_host
	./av1_gpu_bench_host --self-test

clean:
	rm -f av1_gpu_bench_host av1_gpu_bench_aarch64 av1_gpu_bench_asan
