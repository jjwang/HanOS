#!/bin/bash
# Build bash against the HanOS musl sysroot.
set -e

. "$(dirname "$0")/../common.sh"

NAME=bash-5.2.37
URL=https://ftp.gnu.org/gnu/bash/$NAME.tar.gz

fetch_extract "$NAME" "$URL" "$NAME.tar.gz"
cd "$SRC/$NAME"

# HanOS: get_working_directory passed NULL to getcwd. Pass a real buffer so it
# uses the libc getcwd (which works across the /data mount) instead of the
# NULL-buffer path. Idempotent: skips when the source is already patched.
python3 - builtins/common.c <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
old = ("#if defined (GETCWD_BROKEN)\n"
       "      the_current_working_directory = getcwd (0, PATH_MAX);\n"
       "#else\n"
       "      the_current_working_directory = getcwd (0, 0);\n"
       "#endif")
new = ("char cwdbuf[PATH_MAX];\n"
       "      the_current_working_directory = getcwd (cwdbuf, sizeof cwdbuf) ? savestring (cwdbuf) : 0;")
if old in s:
    open(p, "w").write(s.replace(old, new, 1))
    print("bash: patched get_working_directory getcwd")
PY

ac_cv_func_getcwd=yes bash_cv_getcwd_malloc=yes \
    bash_cv_termcap_lib=gnutermcap port_configure \
    --without-bash-malloc \
    --without-curses      \
    --enable-static-link

make -j"$NPROC" LOCAL_LDFLAGS=

install_bin bash
