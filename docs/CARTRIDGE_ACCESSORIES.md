# Cartridge accessory declarations

Cartridge capability belongs to the title's data. A title with a serial gyro
sets `RunOptions::cartridge_gyro = true` in its configuration callback. The
runtime applies that capability after loading the validated original image.
`launcher_expose_gyro` independently declares whether to show the player's
sensitivity control; calibration remains title data.

`GbaGyro::configure(bool)` resets the generic serial gyro and rumble device.
It does not inspect cartridge game codes or identify titles. GPIO pin 0 samples,
pin 1 clocks, pin 2 returns serial data and pin 3 controls rumble. Host input
and mobile sensors feed the same signed sample offset interface.
