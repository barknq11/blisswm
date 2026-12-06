#!/bin/sh
# Build blisswm-VERSION-1.fcNN.x86_64.rpm into dist/, in a fedora container
# as root, from a tarball of this checkout
set -eu
HERE=$(cd "$(dirname "$0")/../.." && pwd)
cd "$HERE"
VERSION=${VERSION:-$(sed -n 's/^VERSION *?*= *//p' Makefile)}

dnf install -y rpm-build rpmdevtools dnf-plugins-core tar gzip
TOP=$(mktemp -d)
mkdir -p "$TOP/SOURCES" "$TOP/SPECS"
sed "s/^Version: .*/Version:        $VERSION/" packaging/fedora/blisswm.spec > "$TOP/SPECS/blisswm.spec"
dnf builddep -y "$TOP/SPECS/blisswm.spec"
tar --exclude=./build --exclude=./dist --exclude=./pkgwork --exclude=./.git --transform "s|^\.|blisswm-$VERSION|" \
	-czf "$TOP/SOURCES/blisswm-$VERSION.tar.gz" .
rpmbuild --define "_topdir $TOP" -bb "$TOP/SPECS/blisswm.spec"
mkdir -p dist
cp "$TOP"/RPMS/*/blisswm-*.rpm dist/
ls dist/*.rpm
