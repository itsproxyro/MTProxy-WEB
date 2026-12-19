CC ?= cc
.DELETE_ON_ERROR:
OUT ?= ../build/tproxy-server
OBJECT_DIR ?= ../build/relay
STATS_OUT ?= ../build/mtproxy-stats
SQLITE_LIBS ?= -lsqlite3
CPPFLAGS += -D_GNU_SOURCE -DMG_TLS=0 -DMG_ENABLE_LOG=0 -DMG_ENABLE_IPV6=1
# Keep the HTTP message layout identical for Mongoose and all its callers.
# Allow browser and reverse-proxy metadata within the existing byte limit.
HTTP_HEADERS ?= 64
CPPFLAGS += -DMG_MAX_HTTP_HEADERS=$(HTTP_HEADERS) -DMG_SOCK_LISTEN_BACKLOG_SIZE=1024
CFLAGS ?= -O2 -g
RELAY_CFLAGS = -std=c11 -Wall -Wextra -Wformat=2 -Wshadow
RELAY_OBJECTS = $(addprefix $(OBJECT_DIR)/,auth.o secret.o config.o http.o state.o mongoose.o)

.PHONY: all stats ctl
all: $(OUT) stats ctl
stats: $(STATS_OUT)

$(STATS_OUT): $(OBJECT_DIR)/stats-server.o $(OBJECT_DIR)/stats-discovery.o $(OBJECT_DIR)/stats-client-ips.o $(OBJECT_DIR)/stats-resources.o $(OBJECT_DIR)/mongoose.o
	$(CC) $(LDFLAGS) -pthread -o $@.tmp $^ -lcrypto $(SQLITE_LIBS)
	mv -f $@.tmp $@

$(OBJECT_DIR)/stats-server.o: ../stats-server.c vendor/mongoose.h Makefile | $(OBJECT_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(RELAY_CFLAGS) -pthread -Ivendor -MMD -MP -c $< -o $@

$(OBJECT_DIR)/stats-discovery.o: ../stats-discovery.c ../stats-discovery.h Makefile | $(OBJECT_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(RELAY_CFLAGS) -MMD -MP -c $< -o $@

$(OBJECT_DIR)/stats-client-ips.o: ../stats-client-ips.c ../stats-client-ips.h Makefile | $(OBJECT_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(RELAY_CFLAGS) -MMD -MP -c $< -o $@

$(OBJECT_DIR)/stats-resources.o: ../stats-resources.c ../stats-resources.h Makefile | $(OBJECT_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(RELAY_CFLAGS) -MMD -MP -c $< -o $@

$(OUT): $(RELAY_OBJECTS)
	$(CC) $(LDFLAGS) -o $@.tmp $^ -lcrypto
	mv -f $@.tmp $@

$(OBJECT_DIR):
	mkdir -p $@

$(OBJECT_DIR)/bridge.inc: bridge.js Makefile | $(OBJECT_DIR)
	od -v -An -tu1 $< | awk '{for (i=1;i<=NF;i++) printf "%s,", $$i; print ""}' > $@.tmp
	mv -f $@.tmp $@

$(OBJECT_DIR)/http.o: $(OBJECT_DIR)/bridge.inc

$(OBJECT_DIR)/%.o: %.c relay.h vendor/mongoose.h Makefile | $(OBJECT_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(RELAY_CFLAGS) -I$(OBJECT_DIR) -MMD -MP -c $< -o $@

$(OBJECT_DIR)/mongoose.o: vendor/mongoose.c vendor/mongoose.h Makefile | $(OBJECT_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -MMD -MP -c $< -o $@

-include $(RELAY_OBJECTS:.o=.d) $(OBJECT_DIR)/stats-server.d $(OBJECT_DIR)/stats-discovery.d $(OBJECT_DIR)/stats-client-ips.d $(OBJECT_DIR)/stats-resources.d

CTL_OBJECTS = $(addprefix $(OBJECT_DIR)/ctl-,main.o files.o web.o dashboard.o probe.o)
ctl: ../build/webproxyctl
../build/webproxyctl: $(CTL_OBJECTS) $(OBJECT_DIR)/secret.o
	$(CC) $(LDFLAGS) -o $@.tmp $^ -ljson-c -lcurl -lcrypto
	mv -f $@.tmp $@

$(OBJECT_DIR)/ctl-%.o: ../ctl/%.c Makefile | $(OBJECT_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(RELAY_CFLAGS) -MMD -MP -c $< -o $@

-include $(CTL_OBJECTS:.o=.d)
