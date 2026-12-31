# DeckOS top-level build.
#   make host     build the host simulator (build/host/deckos_host)
#   make run      build and start the simulator in this terminal
#   make test     build and run the host unit tests
#   make test-net  the same for the network code (needs tools/fetch_vendor.sh)
#   make test-listen  the microphone detectors with made-up sounds
#   make h573     cross-compile the STM32H573I-DK firmware (see ports/h573i_dk)
#   make flash-h573  program the H573I-DK with STM32CubeProgrammer
#   make clean

CORE_SRCS := core/src/deck_event.c core/src/deck_app.c core/src/deck_console.c \
             core/src/deck_shell.c core/src/deck_telemetry.c core/src/deck_main.c \
             core/src/deck_link.c core/src/deck_power.c core/src/deck_intent.c core/src/deck_time.c core/src/deck_log.c core/src/deck_panel.c \
             core/src/deck_crypto.c
APP_SRCS  := apps/apps.c apps/launcher.c apps/sysinfo.c apps/ledlab.c

HOST_CC     ?= cc
HOST_CFLAGS := -std=c99 -Wall -Wextra -Werror -O1 -g -Icore/include

.PHONY: all host run test test-net test-listen h573 flash-h573 clean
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

# Five independent parts, side by side.
test-listen: build/host/test_listen
	@for p in 1 2 3 4 5; do ./build/host/test_listen $$p & pids="$$pids $$!"; done; \
	r=0; for p in $$pids; do wait $$p || r=1; done; exit $$r
build/host/test_listen: $(CORE_SRCS) listen/*.c listen/*.h tests/test_listen.c core/include/*.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=gnu99 -Wall -Wextra -Werror -O2 -g $(LISTEN_CFLAGS) -Icore/include -Ilisten -o $@ \
		$(CORE_SRCS) listen/deck_listen.c tests/test_listen.c -lm

LWIP      := third_party/lwip/src
LWIP_SRCS := $(addprefix $(LWIP)/core/, init.c def.c dns.c inet_chksum.c ip.c mem.c memp.c netif.c pbuf.c raw.c \
               timeouts.c udp.c ipv4/dhcp.c ipv4/etharp.c ipv4/icmp.c ipv4/ip4.c ipv4/ip4_addr.c) $(LWIP)/netif/ethernet.c
test-net: build/host/test_net
	./build/host/test_net
build/host/test_net: $(CORE_SRCS) net/*.c net/*.h net/arch/*.h tests/test_net.c core/include/*.h
	@test -d $(LWIP) || { echo "lwIP not found. Run tools/fetch_vendor.sh"; exit 1; }
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=gnu99 -Wall -Wextra -Werror -O1 -g $(NET_CFLAGS) -Icore/include -Inet -isystem $(LWIP)/include -o $@ \
		$(CORE_SRCS) net/deck_net.c tests/test_net.c $(LWIP_SRCS)

h573:
	$(MAKE) -C ports/h573i_dk

flash-h573:
	$(MAKE) -C ports/h573i_dk flash

clean:
	rm -rf build
	$(MAKE) -C ports/h573i_dk clean
