CC ?= cc
OUT ?= ../build/tproxy-server
OBJECT_DIR ?= ../build/relay
CPPFLAGS += -D_GNU_SOURCE -DMG_TLS=0 -DMG_ENABLE_LOG=0 -DMG_ENABLE_IPV6=1
CFLAGS ?= -O2 -g
RELAY_CFLAGS = -std=c11 -Wall -Wextra -Wformat=2 -Wshadow
RELAY_OBJECTS = $(addprefix $(OBJECT_DIR)/,auth.o config.o http.o state.o mongoose.o)

.PHONY: all
all: $(OUT)

$(OUT): $(RELAY_OBJECTS)
	$(CC) $(LDFLAGS) -o $@ $^ -lcrypto

$(OBJECT_DIR):
	mkdir -p $@

$(OBJECT_DIR)/bridge.inc: bridge.js | $(OBJECT_DIR)
	od -v -An -tu1 $< | awk '{for (i=1;i<=NF;i++) printf "%s,", $$i; print ""}' > $@.tmp
	mv -f $@.tmp $@

$(OBJECT_DIR)/http.o: $(OBJECT_DIR)/bridge.inc

$(OBJECT_DIR)/%.o: %.c relay.h vendor/mongoose.h Makefile | $(OBJECT_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(RELAY_CFLAGS) -I$(OBJECT_DIR) -MMD -MP -c $< -o $@

$(OBJECT_DIR)/mongoose.o: vendor/mongoose.c vendor/mongoose.h Makefile | $(OBJECT_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -MMD -MP -c $< -o $@

-include $(RELAY_OBJECTS:.o=.d)
