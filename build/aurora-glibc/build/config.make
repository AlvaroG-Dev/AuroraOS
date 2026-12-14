# config.make.  Generated from config.make.in by configure.
# Don't edit this file.  Put configuration parameters in configparms instead.

version = 2.39
release = stable

# Installation prefixes.
install_root = $(DESTDIR)
prefix = /usr
exec_prefix = ${prefix}
datadir = ${datarootdir}
libdir = /usr/lib/x86_64-linux-gnu
bindir = ${exec_prefix}/bin
slibdir = /lib64
rtlddir = /lib64
complocaledir = 
sysconfdir = /etc
libexecdir = /usr/lib/x86_64-linux-gnu
rootsbindir = /sbin
infodir = ${datarootdir}/info
includedir = ${prefix}/include
datarootdir = ${prefix}/share
localstatedir = /var
localedir = ${datarootdir}/locale
multidir= .

# Should we use and build ldconfig?
use-ldconfig = yes

# Maybe the `ldd' script must be rewritten.
ldd-rewrite-script = sysdeps/unix/sysv/linux/x86_64/ldd-rewrite.sed

# System configuration.
config-machine = x86_64
base-machine = x86_64
config-vendor = pc
config-os = linux-gnu
config-sysdirs =  sysdeps/unix/sysv/linux/x86_64/64 sysdeps/unix/sysv/linux/x86_64 sysdeps/unix/sysv/linux/x86 sysdeps/x86/nptl sysdeps/unix/sysv/linux/wordsize-64 sysdeps/x86_64/nptl sysdeps/unix/sysv/linux sysdeps/nptl sysdeps/pthread sysdeps/gnu sysdeps/unix/inet sysdeps/unix/sysv sysdeps/unix/x86_64 sysdeps/unix sysdeps/posix sysdeps/x86_64/64 sysdeps/x86_64/fpu/multiarch sysdeps/x86_64/fpu sysdeps/x86/fpu sysdeps/x86_64/multiarch sysdeps/x86_64 sysdeps/x86 sysdeps/ieee754/float128 sysdeps/ieee754/ldbl-96 sysdeps/ieee754/dbl-64 sysdeps/ieee754/flt-32 sysdeps/wordsize-64 sysdeps/ieee754 sysdeps/generic
cflags-cpu = 
asflags-cpu = 

config-extra-cflags = 
config-extra-cppflags = 
config-cflags-nofma = -ffp-contract=off

defines = 
sysheaders = /home/user/AuroraOS/build/aurora-glibc/linux-headers
sysincludes = -nostdinc -isystem /home/user/AuroraOS/build/aurora-toolchain/lib/gcc/x86_64-pc-aurora-gnu/13.3.0/include -isystem /home/user/AuroraOS/build/aurora-toolchain/lib/gcc/x86_64-pc-aurora-gnu/13.3.0/include-fixed -isystem /home/user/AuroraOS/build/aurora-glibc/linux-headers
c++-sysincludes =  -isystem /usr/include/c++/13 -isystem /usr/include/x86_64-linux-gnu/c++/13 -isystem /usr/include/c++/13/backward
c++-cstdlib-header = /usr/include/c++/13/cstdlib
c++-cmath-header = /usr/include/c++/13/cmath
c++-bits-std_abs-h = /usr/include/c++/13/bits/std_abs.h
enable-werror = no

have-z-execstack = yes
have-protected-data = yes
have-insert = yes
have-glob-dat-reloc = yes
with-fp = yes
enable-timezone-tools = yes
unwind-find-fde = no
have-fpie = yes
have-ssp = yes
stack-protector = -fstack-protector-strong
no-stack-protector = -fno-stack-protector -DSTACK_PROTECTOR_LEVEL=0
fortify-source = -Wp,-U_FORTIFY_SOURCE
no-fortify-source = -Wp,-U_FORTIFY_SOURCE
have-selinux = no
have-libaudit = 
have-libcap = 
have-cc-with-libunwind = no
bind-now = yes
have-cxx-thread_local = yes
have-loop-to-function = yes
have-textrel_ifunc = yes

multi-arch = yes

mach-interface-list = 

memory-tagging = no

# Configuration options.
build-shared = yes
build-profile = no
build-static-nss = no
cross-compiling = no
force-install = yes
build-nscd = yes
use-nscd = yes
build-hardcoded-path-in-tests= no
build-pt-chown = no
pthread-in-libc = yes

# Build tools.
CC = /home/user/AuroraOS/build/aurora-toolchain/bin/x86_64-pc-aurora-gnu-gcc
CXX = x86_64-linux-gnu-g++
BUILD_CC = 
CFLAGS = -g -O2
CPPFLAGS-config = 
extra-nonshared-cflags = 
rtld-early-cflags = 
ASFLAGS-config =  -Wa,--noexecstack
AR = /home/user/AuroraOS/build/aurora-toolchain/lib/gcc/x86_64-pc-aurora-gnu/13.3.0/../../../../x86_64-pc-aurora-gnu/bin/ar
NM = /home/user/AuroraOS/build/aurora-toolchain/lib/gcc/x86_64-pc-aurora-gnu/13.3.0/../../../../x86_64-pc-aurora-gnu/bin/nm
MAKEINFO = :
AS = $(CC) -c
BISON = bison
AUTOCONF = no
OBJDUMP = /home/user/AuroraOS/build/aurora-toolchain/lib/gcc/x86_64-pc-aurora-gnu/13.3.0/../../../../x86_64-pc-aurora-gnu/bin/objdump
OBJCOPY = /home/user/AuroraOS/build/aurora-toolchain/lib/gcc/x86_64-pc-aurora-gnu/13.3.0/../../../../x86_64-pc-aurora-gnu/bin/objcopy
GPROF = gprof
READELF = /home/user/AuroraOS/build/aurora-toolchain/lib/gcc/x86_64-pc-aurora-gnu/13.3.0/../../../../x86_64-pc-aurora-gnu/bin/readelf

# Installation tools.
INSTALL = /usr/bin/install -c
INSTALL_PROGRAM = ${INSTALL}
INSTALL_SCRIPT = ${INSTALL}
INSTALL_DATA = ${INSTALL} -m 644
INSTALL_INFO = no
LN_S = ln -s
MSGFMT = :

# Script execution tools.
BASH = /usr/bin/bash
AWK = gawk
PERL = /usr/bin/perl
PYTHON = python3 -B

# Additional libraries.
LIBGD = no

# Package versions and bug reporting configuration.
PKGVERSION = (AuroraOS) 
PKGVERSION_TEXI = (AuroraOS) 
REPORT_BUGS_TO = <https://www.gnu.org/software/libc/bugs.html>
REPORT_BUGS_TEXI = @uref{https://www.gnu.org/software/libc/bugs.html}

# More variables may be inserted below by configure.

with-lld = no
have-gnu-retain = yes
have-z-start-stop-gc = yes
have-depaudit = yes
have-dt-relr = yes
have-no-dynamic-linker = yes
have-static-pie = yes
have-mtls-dialect-gnu2 = yes
config-cflags-wno-ignored-attributes = 
config-cflags-signaling-nans = -fsignaling-nans
supported-fortify = 3
config-cflags-mprefer-vector-width = yes
have-z-mark-plt = yes
enable-cet = yes
enable-x86-isa-level = yes
build-mathvec = yes
have-ifunc = yes
have-gcc-ifunc = yes
build-pic-default = yes
cc-pie-default = yes
build-pie-default = yes
enable-static-pie = yes
