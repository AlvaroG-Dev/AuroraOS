DefinitionBlock ("", "DSDT", 2, "TEST", "TESTDSDT", 1)
{
    OperationRegion (GNVS, SystemMemory, 0x7F001000, 0x20)
    Field (GNVS, AnyAcc, Lock, Preserve)
    {
        OSYS, 16, BNUM, 8, , 4, BFLG, 4,
        Offset (0x08), QW64, 64
    }
    OperationRegion (PMIO, SystemIO, 0x1800, 0x10)
    Field (PMIO, DWordAcc, NoLock, Preserve)
    {
        Offset (0x04), , 3, PBIT, 2, Offset (0x08), PDW, 32
    }
    Scope (\_SB)
    {
        Device (PCI0)
        {
            Name (_HID, EisaId ("PNP0A08"))
            Device (GFX0)
            {
                Name (_ADR, 0x00020000)
                Method (_DOS, 1, NotSerialized) { }
                Device (LCD0) { Name (_ADR, 0x0400) }
            }
            Device (LPCB)
            {
                Name (_ADR, 0x001F0000)
                Device (EC0)
                {
                    Name (_HID, EisaId ("PNP0C09"))
                    Name (_CRS, ResourceTemplate ()
                    {
                        IO (Decode16, 0x0062, 0x0062, 0x00, 0x01)
                        IO (Decode16, 0x0066, 0x0066, 0x00, 0x01)
                    })
                    Name (ECOK, Zero)
                    Name (CNT, Zero)
                    Mutex (ECMX, 0x00)
                    Method (_REG, 2, NotSerialized)
                    {
                        If (LEqual (Arg0, 0x03)) { Store (Arg1, ECOK) }
                    }
                    OperationRegion (ERAM, EmbeddedControl, Zero, 0xFF)
                    Field (ERAM, ByteAcc, Lock, Preserve)
                    {
                        Offset (0x38), B0ST, 4, , 1, B0CH, 1, , 2,
                        Offset (0x40), WTST, 8, WBIT, 1,
                        Offset (0xA0), B0RC, 16, B0FC, 16, B0DC, 16, B0VO, 16
                    }
                    Method (_Q11, 0, NotSerialized)
                    {
                        // Profundo a proposito: metodo dentro de metodo con Ifs.
                        Store (0x05, Local0)
                        If (LGreater (Local0, One)) { If (_OSI ("Windows 2012")) { BRUP (0x86) } }
                    }
                    Method (BRUP, 1, NotSerialized)
                    {
                        If (LNot (_OSI ("Linux")))
                        {
                            Sleep (0x0A)
                            Notify (\_SB.PCI0.GFX0.LCD0, Arg0)
                        }
                    }
                    Method (_Q12, 0, NotSerialized) { Notify (\_SB.VALZ, 0x80) }
                    Method (_Q20, 0, NotSerialized) { Notify (BAT0, 0x80) }
                    Device (BAT0)
                    {
                        Name (_HID, EisaId ("PNP0C0A"))
                        Name (_UID, One)
                        Name (PBIF, Package (0x0D)
                        {
                            One, 0xFFFFFFFF, 0xFFFFFFFF, One, 0xFFFFFFFF,
                            Zero, Zero, One, One, "MODEL", "SERIAL", "LION", "OEM"
                        })
                        Method (_STA, 0, NotSerialized)
                        {
                            If (ECOK) { Return (0x1F) }
                            Return (0x0F)
                        }
                        Method (_BIF, 0, Serialized)
                        {
                            If (LEqual (ECOK, One))
                            {
                                Acquire (ECMX, 0xFFFF)
                                Store (B0DC, Index (PBIF, One))
                                Store (B0FC, Index (PBIF, 0x02))
                                Multiply (B0FC, 0x0A, Local0)
                                Divide (Local0, 0x64, Local1, Index (PBIF, 0x05))
                                Release (ECMX)
                            }
                            Return (PBIF)
                        }
                        Method (_BST, 0, Serialized)
                        {
                            Name (PKG1, Package (0x04) { Zero, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF })
                            If (ECOK)
                            {
                                Acquire (ECMX, 0xFFFF)
                                Store (Zero, Local0)
                                If (B0CH) { Or (Local0, 0x02, Local0) }
                                Else { Or (Local0, One, Local0) }
                                Store (Local0, Index (PKG1, Zero))
                                Store (B0RC, Local1)
                                Store (Local1, Index (PKG1, 0x02))
                                Store (DerefOf (Index (PKG1, 0x02)), Index (PKG1, One))
                                Store (B0VO, Index (PKG1, 0x03))
                                Increment (CNT)
                                Release (ECMX)
                            }
                            Return (PKG1)
                        }
                    }
                }
            }
        }
    }
    Scope (\_SB)
    {
        Device (VALZ)
        {
            Name (_HID, EisaId ("TOS6208"))
            Name (LCDB, 0xE000)
            Method (GHCI, 6, Serialized)
            {
                Name (RV, Package (0x06) { Zero, Zero, Zero, Zero, Zero, Zero })
                Store (0x8000, Index (RV, Zero))
                If (LEqual (Arg1, 0x2A))
                {
                    Store (Zero, Index (RV, Zero))
                    If (LEqual (Arg0, 0xFF00)) { Store (Arg2, LCDB) }
                    Store (LCDB, Index (RV, 0x02))
                }
                Return (RV)
            }
            Name (_WDG, Buffer (0x14)
            {
                0x00, 0x24, 0x14, 0x59, 0xA3, 0xC6, 0xFA, 0x40,
                0xBA, 0xDB, 0x8A, 0x26, 0x52, 0x83, 0x41, 0x00,
                0x80, 0x00, 0x01, 0x08
            })
        }
    }
    Method (TWRT, 0, NotSerialized)
    {
        Store (0x5A, \_SB.PCI0.LPCB.EC0.WTST)
        Store (One, \_SB.PCI0.LPCB.EC0.WBIT)
        Store (0x1234, OSYS)
        Store (0x0C, BFLG)
        Store (0x0102030405060708, QW64)
        Store (0x03, PBIT)
        Store (0xCAFEBABE, PDW)
        Store (Zero, Local0)
        Store (Zero, Local1)
        While (LLess (Local0, 0x05)) { Increment (Local0) Add (Local1, Local0, Local1) }
        Decrement (Local1)
        Return (Local1)
    }
    Method (TRD, 0, NotSerialized)
    {
        Return (Add (BNUM, OSYS))
    }
}
