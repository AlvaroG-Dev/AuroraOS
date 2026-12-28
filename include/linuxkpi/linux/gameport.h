/* Sin puerto de juegos: solo los tipos que los drivers de sonido referencian (CONFIG_GAMEPORT sin definir). */
#ifndef _LKPI_LINUX_GAMEPORT_H
#define _LKPI_LINUX_GAMEPORT_H
struct gameport { int io; };
#endif
