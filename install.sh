#!/bin/sh
# Install the classroom test app on Slackware 15. Run as root from this folder:
#   sh install.sh
set -e
cd "$(dirname "$0")"

if [ "$(id -u)" != 0 ]; then echo "Run this as root (su -)." >&2; exit 1; fi

CONF=/etc/httpd/httpd.conf
CGI=/srv/httpd/cgi-bin/testapp.cgi
DATA=/var/lib/testapp

[ -x testapp.cgi ] || make

install -d -o apache -g apache -m 0750 "$DATA"
install -o root -g root -m 0755 testapp.cgi "$CGI"
install -o root -g root -m 0644 httpd-testapp.conf /etc/httpd/extra/httpd-testapp.conf

cp -p "$CONF" "$CONF.before-testapp.$(date +%Y%m%d%H%M%S)"
# enable CGI (mod_cgid for the event MPM, mod_cgi for prefork)
sed -i -e 's|^\([[:space:]]*\)#\(LoadModule cgid_module .*\)|\1\2|' \
       -e 's|^\([[:space:]]*\)#\(LoadModule cgi_module .*\)|\1\2|' "$CONF"
grep -q 'extra/httpd-testapp.conf' "$CONF" || \
    printf '\n# Classroom test app\nInclude /etc/httpd/extra/httpd-testapp.conf\n' >> "$CONF"

if [ ! -s "$DATA/testapp.db" ] || ! sqlite3 "$DATA/testapp.db" "SELECT 1 FROM config WHERE k='admin_hash'" 2>/dev/null | grep -q 1; then
    echo "Set the teacher admin password:"
    "$CGI" set-password
fi
chown -R apache:apache "$DATA"

apachectl -t
# full stop/start: a graceful reload does not start the mod_cgid daemon when the module is newly enabled
apachectl -k stop || true
sleep 2
apachectl -k start
echo
echo "Done. Students: http://$(hostname)/test   Teacher: http://$(hostname)/test/admin"
