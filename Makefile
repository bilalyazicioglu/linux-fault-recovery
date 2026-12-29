CC        = gcc
CFLAGS   ?= -O2 -g
# Example: make clean all SANITIZE=address,undefined
SANITIZE ?=

override CPPFLAGS += -Iinclude
override CFLAGS   += -std=gnu11 -Wall -Wextra -Wshadow -Wformat=2 -pthread
ifneq ($(SANITIZE),)
override CFLAGS   += -fsanitize=$(SANITIZE) -fno-sanitize-recover=all
endif

PROGRAMS = supervisor worker ckptinfo
HEADERS  = $(wildcard include/*.h)

all: $(PROGRAMS)

supervisor: src/supervisor.c
worker: src/worker.c src/checkpoint.c src/workloads.c
ckptinfo: src/ckptinfo.c src/checkpoint.c src/workloads.c

$(PROGRAMS): $(HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)

test: all
	bash tests/run_tests.sh

bench: all
	bash tests/benchmark.sh

clean:
	rm -f $(PROGRAMS)

.PHONY: all test bench clean
