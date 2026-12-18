// SPDX-License-Identifier: GPL-2.0-only
// Compile this firmware table with iasl -p /tmp/ejd tests/ejd.asl.
// To load it alongside a VM's DSDT, change the signature to "SSDT"
// before compiling and pass -acpitable file=/tmp/ejd.aml to Nephrite.
// Boot ReBIOS with save_acpi enabled and restart into ReBIOS. Extract
// the guest's DSDT in a fresh directory and check the TEST subtree.
//
//   acpixtract -a rebios-guest-acpi.txt
//   acpiexec -di -b 'namespace \_SB.TEST' dsdt.dat
//
// ABS0, REL0 and LATE keep their strings. METH gets "LATE" and CALL
// must be one. MOVE and CHLD get absolute names for \_SB.TEST.CHLD
// and \_SB.TEST.LATE respectively. MISS, TYPE, OMIT, NONE, BADV and
// EMPT must all be present without an _EJD.
DefinitionBlock ("", "DSDT", 2, "REBIOS", "EJDTEST", 1)
{
    Scope (\_SB)
    {
        Device (TEST)
        {
            Name (_HID, "RBI0001")

            // A forward reference and its reciprocal, both to devices
            // identified only by their addresses.
            Device (ABS0)
            {
                Name (_ADR, Zero)
                Name (_EJD, "\\_SB.TEST.LATE")
            }
            Device (REL0)
            {
                Name (_ADR, One)
                Name (_EJD, "^LATE")
            }
            Device (MISS)
            {
                Name (_ADR, 2)
                Name (_EJD, "\\_SB.NONE")
            }
            Device (TYPE)
            {
                Name (_ADR, 3)
                Name (_EJD, "^FUNC")
            }
            Method (FUNC, 0)
            {
                Increment (CALL)
                Return (Zero)
            }
            Device (OMIT)
            {
                Name (_ADR, 4)
                Name (_EJD, "RTC0")
            }
            // ReBIOS supplies its own RTC.
            Device (RTC0) { Name (_HID, EisaId ("PNP0B00")) }
            Device (NONE) { Name (_ADR, 5) }
            Device (LATE)
            {
                Name (_ADR, 6)
                Name (_EJD, "\\_SB.TEST.ABS0")
            }
            Device (METH)
            {
                Name (_ADR, 7)
                Method (_EJD, 0)
                {
                    Increment (CALL)
                    Return ("LATE")
                }
            }
            // The guest gets METH._EJD as a string. Only that method
            // should have run by the time the guest gets CALL.
            Name (CALL, Zero)

            // The guest gets the EC's children one level higher.
            Device (MOVE)
            {
                Name (_ADR, 8)
                Name (_EJD, "^EC00.CHLD")
            }
            Device (EC00)
            {
                Name (_HID, EisaId ("PNP0C09"))
                Device (CHLD)
                {
                    Name (_ADR, 9)
                    Name (_EJD, "^^LATE")
                }
            }
            Device (BADV)
            {
                Name (_ADR, 10)
                Method (_EJD, 0) { Return (_ADR) }
            }
            Device (EMPT)
            {
                Name (_ADR, 11)
                Name (_EJD, "")
            }
        }
    }
}
