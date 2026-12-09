CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

v100-hbm2-overclock: main.c platform_posix.h hbm_core.c hbm_core.h hbm_fleet.c hbm_fleet.h
	$(CC) $(CFLAGS) -o $@ main.c hbm_core.c hbm_fleet.c

v100-hbm2-memtest: memtest.c
	$(CC) $(CFLAGS) -o $@ memtest.c -ldl

.PHONY: all
all: v100-hbm2-overclock v100-hbm2-memtest

test_hbm: test_hbm.c hbm_core.c hbm_core.h
	$(CC) $(CFLAGS) -o $@ test_hbm.c hbm_core.c

test_fleet: test_fleet.c hbm_fleet.c hbm_fleet.h hbm_core.h
	$(CC) $(CFLAGS) -o $@ test_fleet.c hbm_fleet.c

# The real program against a fake card in ./simroot (Linux only).
v100-sim: main.c platform_posix.h sim_card.h hbm_core.c hbm_core.h hbm_fleet.c hbm_fleet.h
	$(CC) $(CFLAGS) -Wno-unused-function -DHBM_OC_SIM 	    '-DSYSFS="simroot/sys"' '-DSTATE_DIR="simroot/state"' 	    '-DLOCK_PATH="simroot/lock"' -o $@ main.c hbm_core.c hbm_fleet.c

.PHONY: test-cli
test-cli: v100-sim
	sh test_cli.sh

PREFIX ?= /usr/local
.PHONY: install
install: all
	install -D -m 755 v100-hbm2-overclock $(DESTDIR)$(PREFIX)/lib/v100-hbm2-overclock/v100-hbm2-overclock
	install -D -m 755 v100-hbm2-memtest $(DESTDIR)$(PREFIX)/lib/v100-hbm2-overclock/v100-hbm2-memtest
	install -d $(DESTDIR)$(PREFIX)/sbin
	ln -sf $(PREFIX)/lib/v100-hbm2-overclock/v100-hbm2-overclock $(DESTDIR)$(PREFIX)/sbin/v100-hbm2-overclock
	install -D -m 644 v100-hbm2-overclock.service $(DESTDIR)/etc/systemd/system/v100-hbm2-overclock.service

.PHONY: test clean
test: test_hbm test_fleet
	./test_hbm
	./test_fleet

clean:
	rm -f v100-hbm2-overclock v100-hbm2-memtest test_hbm test_fleet v100-sim *.exe
	rm -rf simroot
