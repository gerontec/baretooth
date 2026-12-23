# Additional permission for Espressif's binary libraries

softbr-a2dp is licensed under the GNU Affero General Public License, version 3 or (at your option) any later version
([LICENSE](LICENSE)), with this additional permission:

> **Additional permission under GNU AGPL version 3 section 7**
>
> If you modify this Program, or any covered work, by linking or combining it with the Espressif Binaries, the licensors
> of this Program grant you additional permission to convey the resulting work. Whoever receives that work may convey it
> under the same permission. Every other part of it, the application included, stays under the terms of this License.
> Corresponding Source for a non-source form of such a combination, under section 6 or section 13, need not include
> source code for the Espressif Binaries.
>
> "Espressif Binaries" means:
>
> 1. the libraries that Espressif Systems distributes only in binary form in the ESP-IDF repository and its submodules,
>    in any version and in whichever package a copy of them comes (for example PlatformIO's or the Arduino core's);
> 2. copies of those libraries in which only symbols were changed (renamed, weakened, or given a further name for the
>    same code or data), if the Corresponding Source includes the scripts that make them from the originals;
> 3. the ROM code of Espressif's chips.

## What it is for

Every firmware with this library links Espressif's Bluetooth controller and radio libraries (on the ESP32-C6 a copy of
one of them with one symbol weakened and a second name for it) and calls code in the chip's ROM. Espressif gives these
out as binaries only, so nobody could hand on their source, and without this permission nobody could pass on a firmware
built with the library.

It covers the binary libraries inside ESP-IDF (Bluetooth, radio, coexistence, Wi-Fi and the like) and the ROM code. It
does not cover binary libraries that come separately, such as speech or codec components, nor code added to a copy of
Espressif's. Linking the unchanged library into your own application counts as modifying it here.

If you publish an application with this library under the AGPL, give your own files the same permission (the second
header line of the files here does that, with a copy of this document). Without it, others may not be allowed to pass on
your firmware, or one they build from your source: we can give this permission for our code, not for yours.

As section 7 of the AGPL says, you may remove this permission from your own copy. The same then holds for that copy.
