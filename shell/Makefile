# Build s10-shell with the vendored LVGL source in ./lvgl (LVGL 9.2.2, MIT).
CC      ?= gcc
CFLAGS  ?= -O2
CFLAGS  += -I. -Ilvgl -DLV_CONF_INCLUDE_SIMPLE -Wall -Wno-unused-parameter
LVGL_SRC := $(shell find lvgl/src -name '*.c')
LVGL_OBJ := $(LVGL_SRC:%.c=build/%.o)

s10-shell: build/s10-shell.o $(LVGL_OBJ)
	$(CC) -o $@ $^ -lm

build/%.o: %.c lv_conf.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -rf build s10-shell
.PHONY: clean
