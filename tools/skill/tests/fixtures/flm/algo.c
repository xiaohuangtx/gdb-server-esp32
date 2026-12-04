/* 测试用的 CMSIS Flash 算法(不真的烧录)：函数和 FlashDevice 的布局和 Keil 的 FLM 一样，
   PrgData 里有初值数据和清零的数据，扇区表有两种大小 */
struct FlashSectors {
    unsigned long szSector;
    unsigned long AddrSector;
};

struct FlashDevice {
    unsigned short Vers;
    char DevName[128];
    unsigned short DevType;
    unsigned long DevAdr;
    unsigned long szDev;
    unsigned long szPage;
    unsigned long Res;
    unsigned char valEmpty;
    unsigned long toProg;
    unsigned long toErase;
    struct FlashSectors sectors[4];
};

__attribute__((section("DevDscr"), used)) const struct FlashDevice FlashDevice = {
    0x0101, "Test 128KB Flash", 1, 0x08000000, 0x20000, 1024, 0, 0xFF, 100, 500,
    {{0x4000, 0x00000}, {0x10000, 0x10000}, {0xFFFFFFFF, 0xFFFFFFFF}},
};

static volatile unsigned long base = 0x40022000;  /* PrgData，有初值 */
static unsigned long count;                         /* PrgData，清零 */

int Init(unsigned long adr, unsigned long clk, unsigned long fnc) {
    count = fnc;
    return adr == 0 ? 1 : 0;
}

int UnInit(unsigned long fnc) {
    count += fnc;
    return 0;
}

int EraseSector(unsigned long adr) {
    *(volatile unsigned long*)base = adr;
    return 0;
}

int ProgramPage(unsigned long adr, unsigned long sz, unsigned char* buf) {
    while (sz--) {
        *(volatile unsigned char*)adr++ = *buf++;
    }
    return 0;
}
