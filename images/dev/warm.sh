#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Runs before the snapshot is taken. What it uses is in memory when a VM starts from the snapshot,
# and does not have to be read from the disk again.
set -eu

cd /tmp
cat >hello.c <<'EOF'
#include <stdio.h>
int main(void)
{
    puts("hello");
}
EOF
cp hello.c hello.cc
gcc -O2 hello.c -o hello
./hello
g++ -O2 hello.cc -o hello
./hello
rm hello hello.c hello.cc

make --version
git --version
python3 -c 'import json, ssl, urllib.request'
node -e 1
npm --version
