# Build the classroom test CGI on Slackware 15 (gcc, sqlite3, libcrypt)
CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Wformat=2 -Wshadow -D_FORTIFY_SOURCE=2 -fstack-protector-strong -fPIE
LDFLAGS += -pie -Wl,-z,relro,-z,now
LDLIBS   = -lsqlite3 -lcrypt
CGIDIR  ?= /srv/httpd/cgi-bin

testapp.cgi: testapp.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ testapp.c $(LDLIBS)

# Update the live program (run as root). Copies to a temp name and renames, so a
# request arriving mid-copy never sees a half-written file; safe during a test.
install: testapp.cgi
	install -o root -g root -m 0755 testapp.cgi $(CGIDIR)/.testapp.cgi.new
	mv -f $(CGIDIR)/.testapp.cgi.new $(CGIDIR)/testapp.cgi

clean:
	rm -f testapp.cgi

.PHONY: install clean
