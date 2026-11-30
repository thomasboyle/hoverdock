Signed PawnIO modules used by Hoverdock for native CPU package temperature and
desktop/laptop fan control.

IntelMSR.bin
  IA32_PACKAGE_THERM_STATUS / IA32_TEMPERATURE_TARGET (GenuineIntel).
  Origin: LibreHardwareMonitorLib embedded resource (kept from v1.1.63).

AMDFamily17.bin
  ioctl_read_smn for Zen family 17h/19h/1Ah THM_TCON_CUR_TMP (AuthenticAMD).
  Origin: namazso PawnIO.Modules release 0.2.11
    https://github.com/namazso/PawnIO.Modules/releases/download/0.2.11/release_0_2_11.zip

LpcIO.bin
  Super I/O LPC port access (Nuvoton NCT67xx, ITE IT86xx/IT87xx, Fintek F718xx)
  for desktop motherboard fan tachometer readouts and PWM duty control.
  Origin: namazso PawnIO.Modules release 0.2.12
    https://github.com/namazso/PawnIO.Modules/releases/download/0.2.12/release_0_2_12.zip

LpcACPIEC.bin
  ACPI Embedded Controller ports 0x62/0x66 for supported laptop fan telemetry
  and control.
  Origin: namazso PawnIO.Modules release 0.2.12

DellSMM.bin
  Dell BIOS SMM fan telemetry and speed control (XPS, Latitude, Inspiron,
  Precision, Alienware).
  Origin: namazso PawnIO.Modules release 0.2.12

License: GNU Lesser General Public License v2.1 (see COPYING).
Source for the module scripts: https://github.com/namazso/PawnIO.Modules

Temperature and Super I/O register formulas follow LibreHardwareMonitor (MPL-2.0):
  https://github.com/LibreHardwareMonitor/LibreHardwareMonitor
