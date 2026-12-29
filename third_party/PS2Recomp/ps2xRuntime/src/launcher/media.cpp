// The menu's music and background, and the tune for a win: made by L53 with Google Flow and Flow Music.
#include "launcher_internal.h"

#if defined(_WIN32)
#define BR4_SECTION ".section .rdata,\"dr\"\n"
#else
#define BR4_SECTION ".section .rodata,\"a\"\n"
#endif
#define BR4_FILE(name, file)                                                                                                     \
    __asm__(BR4_SECTION ".balign 16\n.globl " #name "\n" #name ":\n.incbin \"" BR4_MEDIA "/" file "\"\n.globl " #name "_end\n" #name \
                        "_end:\n.byte 0\n.balign 16\n.text\n");                                                                                                          \
    extern "C" const unsigned char name[], name##_end[];

BR4_FILE(br4_menu, "menu.ogg")
BR4_FILE(br4_room, "sala.ogg")
BR4_FILE(br4_victory, "victoria.ogg")
BR4_FILE(br4_backdrop, "fondo.bin")

namespace launcher
{
    Media menuMusic() { return {br4_menu, static_cast<size_t>(br4_menu_end - br4_menu)}; }
    Media roomMusic() { return {br4_room, static_cast<size_t>(br4_room_end - br4_room)}; }
    Media victoryMusic() { return {br4_victory, static_cast<size_t>(br4_victory_end - br4_victory)}; }
    Media backdropFrames() { return {br4_backdrop, static_cast<size_t>(br4_backdrop_end - br4_backdrop)}; }
}
