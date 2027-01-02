#!/bin/bash
# Compila el agente que pone el selector de Aurora en los programas Java y lo deja en
# precompiled/usr/share/aurora/java/. Vale para Java 8 en adelante. Necesita: un JDK 11-25.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/user/aurora-java"; OUT="$ROOT/precompiled/usr/share/aurora/java"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
mkdir -p "$OUT" "$T/base" "$T/agente"
javac --release 8 -encoding UTF-8 -Xlint:-options -d "$T/base" "$SRC"/base/org/aurora/*.java
javac --release 8 -encoding UTF-8 -Xlint:-options -cp "$T/base" -d "$T/agente" "$SRC"/agente/org/aurora/*.java
printf 'Premain-Class: org.aurora.Agent\nBoot-Class-Path: aurora-base.jar\nCan-Redefine-Classes: true\n' > "$T/mf"
jar --create --date=2027-01-01T00:00:00Z --file "$OUT/aurora-base.jar" -C "$T/base" .
jar --create --date=2027-01-01T00:00:00Z --file "$OUT/aurora.jar" --manifest "$T/mf" -C "$T/agente" .
echo "OK: $OUT"
