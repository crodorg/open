# open - open anything through a plumb(6)-style rules file
# See LICENSE file for copyright and license details.

include config.mk

all: open

open: open.c config.h config.mk
	${CC} ${CFLAGS} -o $@ open.c ${LDFLAGS}

open-test: open.c config.h config.mk
	${CC} ${CFLAGS} -DOPENTEST -o $@ open.c ${LDFLAGS}

test: open-test
	./test/rules.sh
	./test/run

test-rules: open-test
	./test/rules.sh

clean:
	rm -f open open-test

install: all
	mkdir -p ${DESTDIR}${PREFIX}/bin
	cp -f open ${DESTDIR}${PREFIX}/bin
	chmod 755 ${DESTDIR}${PREFIX}/bin/open
	mkdir -p ${DESTDIR}${MANPREFIX}/man1
	sed "s/VERSION/${VERSION}/g" <open.1 >${DESTDIR}${MANPREFIX}/man1/open.1
	chmod 644 ${DESTDIR}${MANPREFIX}/man1/open.1

uninstall:
	rm -f ${DESTDIR}${PREFIX}/bin/open ${DESTDIR}${MANPREFIX}/man1/open.1

.PHONY: all test test-rules clean install uninstall
