DefinitionBlock ("", "SSDT", 2, "WUJIE", "HpetPs2k", 0x00001000)
{
    External (\HPET, DeviceObj)
    External (\HPET.XSTA, MethodObj)
    External (\HPET.XCRS, MethodObj)
    External (\_SB.PCI0.SBRG.PIC, DeviceObj)
    External (\_SB.PCI0.SBRG.PIC.XCRS, BuffObj)
    External (\_SB.PCI0.SBRG.TMR, DeviceObj)
    External (\_SB.PCI0.SBRG.TMR.XCRS, BuffObj)
    External (\_SB.PCI0.SBRG.RTC0, DeviceObj)
    External (\_SB.PCI0.SBRG.RTC0.XCRS, MethodObj)
    External (\_SB.PCI0.SBRG.PS2K, DeviceObj)
    External (\_SB.PCI0.SBRG.PS2K.XCRS, BuffObj)

    Scope (\HPET)
    {
        Method (_STA, 0, NotSerialized)
        {
            If (_OSI ("Darwin"))
            {
                Return (0x0F)
            }
            Else
            {
                Return (\HPET.XSTA ())
            }
        }

        Method (_CRS, 0, NotSerialized)
        {
            If (_OSI ("Darwin"))
            {
                Return (ResourceTemplate ()
                {
                    IRQNoFlags ()
                        {0,8}
                    Memory32Fixed (ReadWrite,
                        0xFED00000,
                        0x00000400,
                        )
                })
            }
            Else
            {
                Return (\HPET.XCRS ())
            }
        }
    }

    Scope (\_SB.PCI0.SBRG.PIC)
    {
        Method (_CRS, 0, NotSerialized)
        {
            If (_OSI ("Darwin"))
            {
                Return (ResourceTemplate ()
                {
                    IO (Decode16,
                        0x0020,
                        0x0020,
                        0x00,
                        0x02,
                        )
                    IO (Decode16,
                        0x00A0,
                        0x00A0,
                        0x00,
                        0x02,
                        )
                })
            }
            Else
            {
                Return (\_SB.PCI0.SBRG.PIC.XCRS)
            }
        }
    }

    Scope (\_SB.PCI0.SBRG.TMR)
    {
        Method (_CRS, 0, NotSerialized)
        {
            If (_OSI ("Darwin"))
            {
                Return (ResourceTemplate ()
                {
                    IO (Decode16,
                        0x0040,
                        0x0040,
                        0x00,
                        0x04,
                        )
                })
            }
            Else
            {
                Return (\_SB.PCI0.SBRG.TMR.XCRS)
            }
        }
    }

    Scope (\_SB.PCI0.SBRG.RTC0)
    {
        Method (_CRS, 0, Serialized)
        {
            If (_OSI ("Darwin"))
            {
                Return (ResourceTemplate ()
                {
                    IO (Decode16,
                        0x0070,
                        0x0070,
                        0x00,
                        0x02,
                        )
                })
            }
            Else
            {
                Return (\_SB.PCI0.SBRG.RTC0.XCRS ())
            }
        }
    }

    Scope (\_SB.PCI0.SBRG.PS2K)
    {
        Method (_CRS, 0, NotSerialized)
        {
            If (_OSI ("Darwin"))
            {
                Return (ResourceTemplate ()
                {
                    IO (Decode16,
                        0x0060,
                        0x0060,
                        0x00,
                        0x01,
                        )
                    IO (Decode16,
                        0x0064,
                        0x0064,
                        0x00,
                        0x01,
                        )
                    IRQNoFlags ()
                        {1}
                })
            }
            Else
            {
                Return (\_SB.PCI0.SBRG.PS2K.XCRS)
            }
        }
    }
}
