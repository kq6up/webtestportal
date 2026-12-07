# Build the classroom test CGI on Slackware 15 (gcc, sqlite3, libcrypt)
CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Wformat=2 -Wshadow -D_FORTIFY_SOURCE=2 -fstack-protector-strong -fPIE
LDFLAGS += -pie -Wl,-z,relro,-z,now
LDLIBS   = -lsqlite3 -lcrypt

testapp.cgi: testapp.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ testapp.c $(LDLIBS)

clean:
	rm -f testapp.cgi

.PHONY: clean
