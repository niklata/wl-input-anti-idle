.PHONY: generate release debug test

generate:
	meson setup b/release --buildtype=release -Db_lto=true
	meson setup b/debug --buildtype=debugoptimized -Db_sanitize=address,undefined

release:
	meson compile -C b/release

debug:
	meson compile -C b/debug

test: debug
	meson test -C b/debug
