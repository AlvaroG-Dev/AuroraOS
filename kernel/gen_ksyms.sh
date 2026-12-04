#!/bin/sh
# Genera ksyms_gen.h (tabla de simbolos de funciones) desde un ELF enlazado.
# Uso: gen_ksyms.sh kernel.pre.elf > ksyms_gen.h
set -e
nm -n "$1" | awk '
  BEGIN { n = 0; o = 0 }
  $2 ~ /^[tTwW]$/ && $1 ~ /^ffffffff/ && $3 != "" && $3 !~ /^\./ { a[n] = "0x" $1 "ULL"; s[n] = $3; n++ }
  END {
    if (n > 12288) { print "ksyms: demasiados simbolos (" n ")" > "/dev/stderr"; exit 1 }
    print "const uint32_t ksyms_count = " n ";"
    printf "const uint64_t ksyms_addr[12288] = {"
    for (i = 0; i < n; i++) printf "%s,", a[i]
    print "};"
    printf "const uint32_t ksyms_name_off[12288] = {"
    for (i = 0; i < n; i++) { printf "%d,", o; o += length(s[i]) + 1 }
    print "};"
    if (o > 320 * 1024) { print "ksyms: nombres demasiado largos (" o ")" > "/dev/stderr"; exit 1 }
    printf "const char ksyms_names[320 * 1024] = \""
    for (i = 0; i < n; i++) printf "%s\\0", s[i]
    print "\";"
  }'
