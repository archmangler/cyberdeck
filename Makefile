# DeckOS top-level build.
#   make host     build the host simulator (build/host/deckos_host)
#   make run      build and start the simulator in this terminal
#   make test     build and run the host unit tests
#   make h573     cross-compile the STM32H573I-DK firmware (see ports/h573i_dk)
#   make flash-h573  program the H573I-DK with STM32CubeProgrammer
#   make clean

CORE_SRCS := core/src/deck_event.c core/src/deck_app.c core/src/deck_console.c \
             core/src/deck_shell.c core/src/deck_telemetry.c core/src/deck_main.c \
             core/src/deck_link.c core/src/deck_intent.c core/src/deck_time.c core/src/deck_log.c core/src/deck_panel.c \
             core/src/deck_crypto.c
APP_SRCS  := apps/apps.c apps/launcher.c apps/sysinfo.c apps/ledlab.c

HOST_CC     ?= cc
HOST_CFLAGS := -std=c99 -Wall -Wextra -Werror -O1 -g -Icore/include

.PHONY: all host run test h573 flash-h573 clean
all: test host

host: build/host/deckos_host
build/host/deckos_host: $(CORE_SRCS) $(APP_SRCS) ports/host/port_host.c core/include/*.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -o $@ $(CORE_SRCS) $(APP_SRCS) ports/host/port_host.c

run: host
	./build/host/deckos_host

test: build/host/test_core
	./build/host/test_core
build/host/test_core: $(CORE_SRCS) tests/test_core.c tests/peer_link.c core/include/*.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -o $@ $(CORE_SRCS) tests/test_core.c tests/peer_link.c

h573:
	$(MAKE) -C ports/h573i_dk

flash-h573:
	$(MAKE) -C ports/h573i_dk flash

clean:
	rm -rf build
	$(MAKE) -C ports/h573i_dk clean
