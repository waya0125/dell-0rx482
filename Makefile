CC      := gcc
CFLAGS  := -Wall -Wextra -Werror -std=c11 -O2 -Isrc

CORE_SRC := src/saa7164_pci.c src/tco_demod.c src/tda18271_isdbt.c

.PHONY: all test clean

all: rx482-probe recrx482

rx482-probe: $(CORE_SRC) src/main.c
	$(CC) $(CFLAGS) -o $@ $^

recrx482: $(CORE_SRC) src/recrx482.c
	$(CC) $(CFLAGS) -static -o $@ $^

test_moonfish: $(CORE_SRC) tests/test_moonfish.c
	$(CC) $(CFLAGS) -o $@ $^

test: test_moonfish
	./test_moonfish

clean:
	rm -f rx482-probe recrx482 test_moonfish
