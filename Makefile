CC      ?= cc
CFLAGS  ?= -O2 -g
WARN     = -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wvla
B       ?= build
ALL_CFLAGS = -std=c11 -D_GNU_SOURCE -D_DARWIN_C_SOURCE -Iinclude -Isrc $(WARN) $(CFLAGS) $(SAN) -pthread -MMD -MP

# The CRC instructions are optional in the ARMv8.0 baseline that gcc targets.
ifeq ($(shell uname -s)-$(shell uname -m),Linux-aarch64)
ALL_CFLAGS += -march=armv8-a+crc
endif

LIB_OBJ = $(patsubst src/%.c,$(B)/%.o,$(wildcard src/*.c))
BINS    = $(B)/test_unit $(B)/test_db $(B)/test_crash $(B)/bench $(B)/cinder

all: $(B)/libcinder.a $(BINS)

$(B)/libcinder.a: $(LIB_OBJ)
	$(AR) rcs $@ $^
$(B)/%.o: src/%.c | $(B)
	$(CC) $(ALL_CFLAGS) -c $< -o $@
$(B)/%: tests/%.c $(B)/libcinder.a
	$(CC) $(ALL_CFLAGS) $< $(B)/libcinder.a -o $@
$(B)/%: tools/%.c $(B)/libcinder.a
	$(CC) $(ALL_CFLAGS) $< $(B)/libcinder.a -o $@
$(B):
	mkdir -p $@

test: all
	$(B)/test_unit
	$(B)/test_db
	$(B)/test_crash
asan:
	$(MAKE) test B=build-asan CFLAGS="-O1 -g -fno-omit-frame-pointer" SAN="-fsanitize=address,undefined -fno-sanitize-recover=all"
tsan:
	$(MAKE) test B=build-tsan CFLAGS="-O1 -g" SAN="-fsanitize=thread"
bench: all
	$(B)/bench
clean:
	rm -rf build build-*

-include $(wildcard $(B)/*.d)
.PHONY: all test asan tsan bench clean
