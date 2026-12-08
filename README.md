# Web Test Portal

A small classroom test-taking web app for Apache, written in C with SQLite.
Students sign in with a 4-character class session code plus their first and
last name, take a multiple-choice test, and see their score when they submit.
The teacher admin page manages tests, class sessions and scores.

It runs as a single CGI program on port 80 (or 443), so it works with
GoGuardian and other filters that only allow standard ports.

## Features

- Questions are loaded from a CSV. Column A holds the correct answer.
- Every student gets the questions in a shuffled order, and the answer
  choices of every question are shuffled too.
- One 4-character session code per class period. A code only admits students
  to its own class session, and you can close or reopen it at any time.
- One attempt per name in a session. If a Chromebook crashes or the tab
  closes, signing in again with the same code and name resumes the test.
  Answers save automatically as they are clicked.
- After submitting, students see their score only (e.g. 47 / 60, 78%).
- The admin scores page is sorted by last name, shows who is still in
  progress, refreshes every 30 seconds, and has a CSV download and a
  per-student Reset button.
- A live answer grid (students down the side, question numbers across the
  top) turns each square green or red as students answer, so you can spot
  unusual patterns while the test is still running.
- The page source never reveals the correct answer; grading happens on the
  server.

## Files

| File | What it is |
|------|------------|
| `testapp.c` | The whole application (student pages, admin pages, CSV import, CLI) |
| `Makefile` | Builds `testapp.cgi` |
| `httpd-testapp.conf` | Apache snippet that maps `/test` to the program |
| `install.sh` | Installs everything on Slackware 15 (run as root) |
| `examples/semester-final-period-1.csv` | Sample question file |

## Requirements

Written for Slackware 15 with its stock Apache 2.4. Needs:

- `gcc`, `make`
- SQLite 3 with headers (`/usr/include/sqlite3.h`, `libsqlite3`)
- `libcrypt` (glibc/libxcrypt; used for SHA-512 password hashing)
- Apache with `mod_cgid` (event MPM, the Slackware default) or `mod_cgi` (prefork)

All of these are part of a full Slackware 15 install.

## Install

As root, from this folder:

```sh
cd ~chris/webtestportal
sh install.sh
```

`install.sh` does the following:

1. Builds `testapp.cgi` if it isn't built yet.
2. Creates `/var/lib/testapp` (owned by `apache`) for the database.
3. Installs the program to `/srv/httpd/cgi-bin/testapp.cgi` and the Apache
   snippet to `/etc/httpd/extra/httpd-testapp.conf`.
4. Backs up `/etc/httpd/httpd.conf` to `httpd.conf.before-testapp.<date>`,
   un-comments the `mod_cgid` / `mod_cgi` LoadModule lines, and adds
   `Include /etc/httpd/extra/httpd-testapp.conf`.
5. Asks you to set the teacher admin password (first install only).
6. Checks the config with `apachectl -t` and does a full stop/start of
   Apache. A full restart is needed the first time: a graceful reload does
   not start the CGI daemon, which shows up as "503 Service Unavailable".

When it finishes:

- Students: `http://hank/test`
- Teacher: `http://hank/test/admin`

### Installing by hand

If you'd rather not use the script:

```sh
make
mkdir -p /var/lib/testapp && chown apache:apache /var/lib/testapp && chmod 750 /var/lib/testapp
install -m 755 testapp.cgi /srv/httpd/cgi-bin/testapp.cgi
install -m 644 httpd-testapp.conf /etc/httpd/extra/httpd-testapp.conf
# in /etc/httpd/httpd.conf: un-comment "LoadModule cgid_module ..." and add:
#   Include /etc/httpd/extra/httpd-testapp.conf
/srv/httpd/cgi-bin/testapp.cgi set-password
chown -R apache:apache /var/lib/testapp
apachectl -t && apachectl -k stop; sleep 2; apachectl -k start
```

## Using it

### Teacher

1. Go to `http://hank/test/admin` and log in.
2. **Upload a test:** choose the CSV and give the test a name. The next
   page shows every question with the correct answer marked, and tells you
   if any rows were skipped.
3. **Create a class session:** type the class name (e.g. "Period 1"), pick
   the test, and click *Create session code*. The session page shows the
   code in large type so you can project it.
4. Watch the scores page as students work. Use *Close session* when the
   period ends so nobody else can sign in with that code.
5. Click *Live answer grid* on the scores page for a spreadsheet-style view:
   one row per student (sorted by last name) and one column per question
   number from your CSV. A square is green when the student's current
   answer is correct, red when it is wrong, and gray until they answer it.
   Because every student's test is shuffled, squares fill in out of order.
   The row shows answered/correct counts, the bottom row shows the percent
   correct per question, and the page refreshes every 10 seconds.
6. *Download scores (CSV)* for your gradebook. *Reset* deletes one
   student's attempt so they can take it again.

Create a separate session for each period so each class gets its own code
and its own score list.

### Students

1. Open `http://hank/test`.
2. Enter the session code, first name and last name, and click *Start test*.
3. Answer the questions (they save as you go) and click *Submit test*.
4. The score appears on screen.

Names are matched without regard to capitalization or extra spaces, so
"ada lovelace" and "Ada  Lovelace" are the same student. A different
spelling ("Jon" vs "John") counts as a different student.

## CSV format

| Column | Contents |
|--------|----------|
| A | The correct answer |
| B | The question |
| C, D, E | Wrong answers (at least one is required) |

- A header row whose column B starts with "Question" is skipped.
- Leading question numbers such as `1. ` are removed, since questions are
  shuffled anyway.
- Quoted fields, commas inside quotes, and UTF-8 (with or without a BOM) are
  all fine. Save from Excel or Google Sheets as "CSV UTF-8".
- Rows missing a question, the correct answer, or any wrong answer are
  skipped and counted on the upload page.

See `examples/semester-final-period-1.csv`.

## Command line

Run on hank as root:

```sh
/srv/httpd/cgi-bin/testapp.cgi set-password                 # change the teacher password (logs out all admin sessions)
/srv/httpd/cgi-bin/testapp.cgi import "Unit 3 Quiz" quiz.csv # load a CSV without the web page
```

Set `TESTAPP_DB=/path/to/file.db` to point either command at a different
database (handy for testing).

## Updating the program

After changing `testapp.c`, as root:

```sh
make install
```

This swaps the program in with an atomic rename, so it is safe to do even
while a class is taking a test. No Apache restart is needed for program
updates. The database schema is
created automatically and existing data is kept.

## Data and backups

Everything lives in `/var/lib/testapp/testapp.db` (SQLite, WAL mode). To
back it up while the server is running:

```sh
sqlite3 /var/lib/testapp/testapp.db ".backup /root/testapp-$(date +%F).db"
```

## Troubleshooting

| Symptom | Cause / fix |
|---------|-------------|
| 404 at `/test` | The `Include` line is missing from `httpd.conf`, or Apache wasn't restarted |
| 503 Service Unavailable | `mod_cgid` was enabled by a graceful reload. Do `apachectl -k stop; sleep 2; apachectl -k start` |
| "Server error" page | Check `/var/log/httpd/error_log`. Usually `/var/lib/testapp` is not owned by `apache` |
| Admin page says no password is set | Run `testapp.cgi set-password` as root |
| "That session code isn't open" | Wrong code, or the session is closed on the admin page |

## Security notes

- The admin password is stored as a salted SHA-512 crypt hash. Admin logins
  last 12 hours, and every admin form carries a CSRF token.
- Session codes use 32 characters with no look-alikes (no O/0 or I/1).
- All student input is HTML-escaped. Exported CSV cells that start with
  `= + - @` are prefixed with `'` so spreadsheets don't run them as formulas.
- Over plain HTTP, the admin password crosses the network unencrypted. On a
  school LAN that is usually acceptable; to add HTTPS, enable `mod_ssl` and
  `extra/httpd-ssl.conf` with a certificate. The app sets the cookie
  `Secure` flag automatically when it is served over HTTPS.

## Uninstall

```sh
rm /srv/httpd/cgi-bin/testapp.cgi /etc/httpd/extra/httpd-testapp.conf
# remove the "Include /etc/httpd/extra/httpd-testapp.conf" line from httpd.conf
apachectl -k graceful
# rm -r /var/lib/testapp   # only if you also want to delete all tests and scores
```
