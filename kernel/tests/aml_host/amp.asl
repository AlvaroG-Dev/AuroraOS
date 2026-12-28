DefinitionBlock ("", "DSDT", 2, "AURORA", "AMPTEST", 1)
{
  Scope (\_SB)
  {
    Device (I2C1) { Name (FMCN, Package () { 0x64, 0xC8, 0x1E }) Name (_HID, "AMDI0010") Name (_UID, 1)
      Name (_CRS, ResourceTemplate () {
        Memory32Fixed (ReadWrite, 0xFEDC5000, 0x1000)
        Interrupt (ResourceConsumer, Edge, ActiveHigh, Exclusive) { 14 } }) }
    Device (GPIO) { Name (_HID, "AMDI0030") Name (_UID, 0)
      Name (_CRS, ResourceTemplate () { Memory32Fixed (ReadWrite, 0xFED81500, 0x300) }) }
    Device (SPKR)
    {
      Name (_HID, "CSC3551")
      Name (_SUB, "17AA3847")
      Name (_UID, One)
      Method (_STA, 0) { Return (0x0F) }
      Method (_CRS, 0, Serialized)
      {
        Name (RBUF, ResourceTemplate () {
          I2cSerialBusV2 (0x0044, ControllerInitiated, 0x000F4240, AddressingMode7Bit, "\\_SB.I2C1", 0x00, ResourceConsumer, , Exclusive,)
          I2cSerialBusV2 (0x0041, ControllerInitiated, 0x000F4240, AddressingMode7Bit, "\\_SB.I2C1", 0x00, ResourceConsumer, , Exclusive,)
          GpioIo (Shared, PullUp, 0, 0, IoRestrictionOutputOnly, "\\_SB.GPIO", 0, ResourceConsumer, , ) { 0x0006 }
          GpioInt (Edge, ActiveBoth, Shared, PullUp, 0x0064, "\\_SB.GPIO", 0, ResourceConsumer, , ) { 0x0008 }
        })
        Name (ABUF, ResourceTemplate () { GpioIo (Shared, PullNone, 0, 0, IoRestrictionInputOnly, "\\_SB.GPIO", 0, ResourceConsumer, , ) { 0x0017 } })
        CreateWordField (RBUF, 0x10, SADR)
        If (LEqual (SADR, 0x44)) { Store (0x40, SADR) }
        Return (ConcatenateResTemplate (RBUF, ABUF))
      }
      Method (_DSM, 4)
      {
        If (LEqual (Arg0, ToUUID ("50d90cdc-3de4-4f18-b528-c7fe3b71f40d")))
        {
          If (LEqual (Arg2, Zero)) { Return (Buffer (One) { 0x21 }) }
          If (LEqual (Arg2, 0x05)) { Return (One) }
        }
        Return (Buffer (One) { 0x00 })
      }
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
    }
  }
}
