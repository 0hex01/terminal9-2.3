CXX      ?= g++
PKGS      = gtk+-3.0 vte-2.91
CXXFLAGS += -O2 -Wall $(shell pkg-config --cflags $(PKGS))
LDLIBS   += $(shell pkg-config --libs $(PKGS))

PREFIX   ?= /usr/local
BLSH_ARCHIVE = shell/ble-0.4.0-devel3-2.tar.xz
BLSH_PATCH = shell/blesh-terminal9.patch

terminal9: terminal9.cpp | shell/blesh/ble.sh
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDLIBS)

shell/blesh/ble.sh: $(BLSH_ARCHIVE) $(BLSH_PATCH)
	mkdir -p shell/blesh
	tar -xJf $< --strip-components=1 -C shell/blesh
	patch --batch --forward --fuzz=0 --no-backup-if-mismatch --directory=shell/blesh -p1 < $(BLSH_PATCH)
	touch $@

install: terminal9
	install -Dm755 terminal9 "$(DESTDIR)$(PREFIX)/bin/terminal9"
	install -Dm644 shell/terminal9.bashrc "$(DESTDIR)$(PREFIX)/share/terminal9/terminal9.bashrc"
	cp -R shell/blesh "$(DESTDIR)$(PREFIX)/share/terminal9/"

package:
	$(MAKE) install DESTDIR="$(CURDIR)/pkg" PREFIX=/usr
	dpkg-deb --root-owner-group --build pkg .

tests/selection: tests/selection.cpp terminal9.cpp
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDLIBS)

test: tests/selection
	./tests/selection

clean:
	rm -f terminal9
	rm -f tests/selection
	rm -rf shell/blesh

.DELETE_ON_ERROR:
.PHONY: install package test clean
