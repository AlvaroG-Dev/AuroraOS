// Portatil simulado con dos amplificadores CS35L41 en un bus I2C que solo existe en las pruebas
// (AURF0001, kernel/linuxkpi/drivers/lkpi_snd_amps/amps_fake.c). Dos variantes:
//   iasl -p /tmp/amp tests/audio/amp-ssdt.asl            CSC3551 con sus propiedades en _DSD
//   iasl -DLEGION -p /tmp/amp tests/audio/amp-ssdt.asl   CLSA0100 sin _DSD (17AA:3847, tabla de Linux)
// y en QEMU: -device intel-hda -device hda-duplex -acpitable file=/tmp/amp.aml
// El codec de QEMU no es Realtek, asi que el driver arranca pero no se une a la tarjeta de sonido;
// para eso el codec tiene que decir ALC287 (10ec0287) y subsistema 17aa3847.
DefinitionBlock ("", "SSDT", 2, "AURORA", "AMPTEST", 1)
{
  Scope (\_SB)
  {
    Device (I2C1) { Name (_HID, "AURF0001") Name (_UID, 1)
      Name (_CRS, ResourceTemplate () {
        Memory32Fixed (ReadWrite, 0xFEDC5000, 0x1000)
        Interrupt (ResourceConsumer, Edge, ActiveHigh, Exclusive) { 14 } }) }
    Device (GPIO) { Name (_HID, "AMDI0030") Name (_UID, 0)
      Name (_CRS, ResourceTemplate () { Memory32Fixed (ReadWrite, 0xFED81500, 0x300) }) }
    Device (SPKR)
    {
#ifdef LEGION
      Name (_HID, "CLSA0100")
#else
      Name (_HID, "CSC3551")
#endif
      Name (_SUB, "17AA3847")
      Name (_UID, One)
      Method (_STA, 0) { Return (0x0F) }
      Method (_CRS, 0, Serialized)
      {
        Name (RBUF, ResourceTemplate () {
          I2cSerialBusV2 (0x0040, ControllerInitiated, 0x000F4240, AddressingMode7Bit, "\\_SB.I2C1", 0x00, ResourceConsumer, , Exclusive,)
          I2cSerialBusV2 (0x0041, ControllerInitiated, 0x000F4240, AddressingMode7Bit, "\\_SB.I2C1", 0x00, ResourceConsumer, , Exclusive,)
          GpioIo (Shared, PullUp, 0, 0, IoRestrictionOutputOnly, "\\_SB.GPIO", 0, ResourceConsumer, , ) { 0x0006 }
          GpioInt (Edge, ActiveBoth, Shared, PullUp, 0x0064, "\\_SB.GPIO", 0, ResourceConsumer, , ) { 0x0008 }
        })
        Name (ABUF, ResourceTemplate () { GpioIo (Shared, PullNone, 0, 0, IoRestrictionInputOnly, "\\_SB.GPIO", 0, ResourceConsumer, , ) { 0x0017 } })
        CreateWordField (RBUF, 0x10, SADR)
        Return (ConcatenateResTemplate (RBUF, ABUF))
      }
#ifndef LEGION
      Name (_DSD, Package (0x02)
      {
        ToUUID ("daffd814-6eba-4d8c-8a91-bc9bbf4aa301"),
        Package (0x07)
        {
          Package (0x02) { "cirrus,dev-index", Package (0x02) { 0x40, 0x41 } },
          Package (0x02) { "reset-gpios", Package (0x08) { SPKR, Zero, Zero, Zero, SPKR, Zero, Zero, Zero } },
          Package (0x02) { "cirrus,speaker-position", Package (0x02) { Zero, One } },
          Package (0x02) { "cirrus,gpio1-func", Package (0x02) { One, One } },
          Package (0x02) { "cirrus,gpio2-func", Package (0x02) { 0x02, 0x02 } },
          Package (0x02) { "cirrus,boost-type", Package (0x02) { One, One } },
          Package (0x02) { "cirrus,single", 0x5A }
        }
      })
#endif
    }
  }
}
