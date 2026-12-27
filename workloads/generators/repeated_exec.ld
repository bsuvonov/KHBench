/* Keep the startup stub and the measured instruction pages in separate VMAs. */
ENTRY(_start)
PHDRS {
    startup PT_LOAD FILEHDR PHDRS FLAGS(5);
    code PT_LOAD FLAGS(5);
    stack PT_GNU_STACK FLAGS(6);
}
SECTIONS {
    . = 0x400000 + SIZEOF_HEADERS;
    .text : { *(.text) } :startup
    . = 0x600000;
    .routines : { *(.routines) } :code
    ASSERT(SIZEOF(.routines) == 256 * 4096, "invalid routine table")
}
