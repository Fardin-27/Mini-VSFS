// Build: gcc -O2 -std=c17 -Wall -Wextra mkfs_builder.c -o mkfs_builder

#define _FILE_OFFSET_BITS 64

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>

#define BS 4096u // block size
#define INODE_SIZE 128u
#define ROOT_INO 1u

uint64_t g_random_seed = 0; // reserved if you later want a seed

// ===== On-disk structures (match spec) =====
#pragma pack(push, 1)
typedef struct {
    uint32_t magic;                 // 0x4D565346 ("MVSF")
    uint32_t version;               // 1
    uint32_t block_size;            // 4096
    uint64_t total_blocks;          // size_kib * 1024 / 4096
    uint64_t inode_count;           // from CLI parameter
    uint64_t inode_bitmap_start;    // 1
    uint64_t inode_bitmap_blocks;   // 1
    uint64_t data_bitmap_start;     // 2
    uint64_t data_bitmap_blocks;    // 1
    uint64_t inode_table_start;     // 3
    uint64_t inode_table_blocks;    // computed
    uint64_t data_region_start;     // computed
    uint64_t data_region_blocks;    // computed
    uint64_t root_inode;            // 1
    uint64_t mtime_epoch;           // build time
    uint32_t flags;                 // 0
    uint32_t checksum;              // crc32(superblock[0..4091])
} superblock_t;
#pragma pack(pop)
_Static_assert(sizeof(superblock_t) == 116, "superblock must fit in one block");

#pragma pack(push,1)
typedef struct {
    uint16_t mode;                  // 0040000=dir, 0100000=file
    uint16_t links;                 // 2 for root, 1 for files
    uint32_t uid;                   // 0
    uint32_t gid;                   // 0
    uint64_t size_bytes;
    uint64_t atime;
    uint64_t mtime;
    uint64_t ctime;
    uint32_t direct[12];            // absolute data block numbers
    uint32_t reserved_0;            // 0
    uint32_t reserved_1;            // 0
    uint32_t reserved_2;            // 0
    uint32_t proj_id;               // your group ID
    uint32_t uid16_gid16;           // 0
    uint64_t xattr_ptr;             // 0
    uint64_t inode_crc;             // low 4 bytes: crc32 of bytes [0..119]
} inode_t;
#pragma pack(pop)
_Static_assert(sizeof(inode_t)==INODE_SIZE, "inode size mismatch");

#pragma pack(push,1)
typedef struct {
    uint32_t inode_no;              // 0 if free
    uint8_t  type;                  // 1=file, 2=dir
    char     name[58];              // null-terminated
    uint8_t  checksum;              // XOR of bytes 0..62
} dirent64_t;
#pragma pack(pop)
_Static_assert(sizeof(dirent64_t)==64, "dirent size mismatch");

// File mode constants (octal)
#define S_IFREG 0100000
#define S_IFDIR 0040000

// ========================== Helpers provided ==========================
uint32_t CRC32_TAB[256];
void crc32_init(void){
    for (uint32_t i=0;i<256;i++){
        uint32_t c=i;
        for(int j=0;j<8;j++) c = (c&1)?(0xEDB88320u^(c>>1)):(c>>1);
        CRC32_TAB[i]=c;
    }
}
uint32_t crc32(const void* data, size_t n){
    const uint8_t* p=(const uint8_t*)data; uint32_t c=0xFFFFFFFFu;
    for(size_t i=0;i<n;++i) c = CRC32_TAB[(c^p[i])&0xFF] ^ (c>>8);
    return c ^ 0xFFFFFFFFu;
}
static uint32_t superblock_crc_finalize(superblock_t *sb) {
    sb->checksum = 0;
    uint32_t s = crc32((void *) sb, BS - 4);
    sb->checksum = s;
    return s;
}
void inode_crc_finalize(inode_t* ino){
    uint8_t tmp[INODE_SIZE]; memcpy(tmp, ino, INODE_SIZE);
    memset(&tmp[120], 0, 8);
    uint32_t c = crc32(tmp, 120);
    ino->inode_crc = (uint64_t)c;
}
void dirent_checksum_finalize(dirent64_t* de) {
    const uint8_t* p = (const uint8_t*)de;
    uint8_t x = 0;
    for (int i = 0; i < 63; i++) x ^= p[i];   // ino(4)+type(1)+name(58)
    de->checksum = x;
}

// bitmaps
static inline void set_bit(uint8_t *bitmap, int bit_num) {
    bitmap[bit_num / 8] |= (1u << (bit_num % 8));
}

// ========================== CLI & main ==========================
static void print_usage(const char *progname) {
    fprintf(stderr, "Usage: %s --image <out.img> --size-kib <180..4096> --inodes <128..512>\n", progname);
    fprintf(stderr, "  --image: output image file name\n");
    fprintf(stderr, "  --size-kib: size in KiB (multiple of 4)\n");
    fprintf(stderr, "  --inodes: number of inodes\n");
}

static int parse_arguments(int argc, char **argv, char **image_name, int *size_kib, int *inodes) {
    static struct option long_options[] = {
        {"image", required_argument, 0, 'i'},
        {"size-kib", required_argument, 0, 's'},
        {"inodes", required_argument, 0, 'n'},
        {0, 0, 0, 0}
    };
    *image_name = NULL; *size_kib = 0; *inodes = 0;
    int opt, option_index = 0;
    while ((opt = getopt_long(argc, argv, "", long_options, &option_index)) != -1) {
        switch (opt) {
            case 'i': *image_name = optarg; break;
            case 's': *size_kib = atoi(optarg); break;
            case 'n': *inodes = atoi(optarg); break;
            default: return -1;
        }
    }
    if (!*image_name || *size_kib == 0 || *inodes == 0) return -1;
    if (*size_kib < 180 || *size_kib > 4096 || (*size_kib % 4) != 0) return -1;
    if (*inodes < 128 || *inodes > 512) return -1;
    return 0;
}

int main(int argc, char **argv) {
    crc32_init();

    char *image_name; int size_kib, inode_count;
    if (parse_arguments(argc, argv, &image_name, &size_kib, &inode_count) != 0) {
        print_usage(argv[0]);
        return 1;
    }

    // ---- Layout math (spec) ----
    uint64_t total_blocks = (uint64_t)size_kib * 1024u / BS;
    uint32_t inodes_per_block = BS / INODE_SIZE;   // 32
    uint64_t inode_table_blocks = (inode_count + inodes_per_block - 1) / inodes_per_block;
    uint64_t data_region_start  = 3 + inode_table_blocks; // [0]=sb,[1]=inode bm,[2]=data bm,[3..]=inode table
    uint64_t data_region_blocks = (total_blocks > data_region_start) ? (total_blocks - data_region_start) : 0;
    if (data_region_blocks == 0) {
        fprintf(stderr, "Error: Not enough space for data region\n");
        return 1;
    }

    printf("Creating MiniVSFS:\n");
    printf("  Image: %s\n", image_name);
    printf("  Size: %d KiB (%" PRIu64 " blocks)\n", size_kib, total_blocks);
    printf("  Inodes: %d\n", inode_count);
    printf("  Inode table: blocks 3..%" PRIu64 " (%" PRIu64 " blocks)\n",
           2 + inode_table_blocks, inode_table_blocks);
    printf("  Data region: blocks %" PRIu64 "..%" PRIu64 " (%" PRIu64 " blocks)\n",
           data_region_start, total_blocks - 1, data_region_blocks);

    FILE *img = fopen(image_name, "wb");
    if (!img) {
        fprintf(stderr, "Error: Cannot create %s: %s\n", image_name, strerror(errno));
        return 1;
    }

    uint8_t *block = (uint8_t*)calloc(1, BS);
    if (!block) { fprintf(stderr, "OOM\n"); fclose(img); return 1; }

    time_t build_time = time(NULL);

    // 1) superblock (block 0)
    superblock_t *sb = (superblock_t *)block;
    memset(sb, 0, sizeof(*sb));
    sb->magic = 0x4D565346u;  // "MVSF"
    sb->version = 1;
    sb->block_size = BS;
    sb->total_blocks = total_blocks;
    sb->inode_count = (uint64_t)inode_count;
    sb->inode_bitmap_start = 1;
    sb->inode_bitmap_blocks = 1;
    sb->data_bitmap_start = 2;
    sb->data_bitmap_blocks = 1;
    sb->inode_table_start = 3;
    sb->inode_table_blocks = inode_table_blocks;
    sb->data_region_start = data_region_start;
    sb->data_region_blocks = data_region_blocks;
    sb->root_inode = ROOT_INO;
    sb->mtime_epoch = (uint64_t)build_time;
    sb->flags = 0;
    superblock_crc_finalize(sb);
    if (fwrite(block, BS, 1, img) != 1) { fprintf(stderr, "Error writing superblock\n"); goto done; }

    // 2) inode bitmap (block 1)
    memset(block, 0, BS);
    // bit0 -> inode #1 (root)
    block[0] |= 1u;
    if (fwrite(block, BS, 1, img) != 1) { fprintf(stderr, "Error writing inode bitmap\n"); goto done; }

    // 3) data bitmap (block 2)
    memset(block, 0, BS);
    // bit0 -> first data block for root directory
    block[0] |= 1u;
    if (fwrite(block, BS, 1, img) != 1) { fprintf(stderr, "Error writing data bitmap\n"); goto done; }

    // 4) inode table (blocks 3..)
    for (uint64_t i = 0; i < inode_table_blocks; i++) {
        memset(block, 0, BS);
        if (i == 0) {
            inode_t *inodes = (inode_t *)block;
            memset(&inodes[0], 0, sizeof(inode_t));
            inodes[0].mode  = S_IFDIR;
            inodes[0].links = 2; // . and ..
            inodes[0].uid = inodes[0].gid = 0;
            inodes[0].size_bytes = 2u * sizeof(dirent64_t); // two entries initially
            inodes[0].atime = inodes[0].mtime = inodes[0].ctime = (uint64_t)build_time;
            inodes[0].direct[0] = (uint32_t)data_region_start;
            for (int j=1;j<12;j++) inodes[0].direct[j] = 0;
            inodes[0].proj_id = 17; // <- put your group ID here
            inodes[0].xattr_ptr = 0;
            inode_crc_finalize(&inodes[0]);
        }
        if (fwrite(block, BS, 1, img) != 1) { fprintf(stderr, "Error writing inode table\n"); goto done; }
    }

    // 5) data region (write root dir block + zero the rest)
    for (uint64_t i = 0; i < data_region_blocks; i++) {
        memset(block, 0, BS);
        if (i == 0) {
            dirent64_t *de = (dirent64_t*)block;
            // "."
            memset(&de[0], 0, sizeof(dirent64_t));
            de[0].inode_no = ROOT_INO;
            de[0].type = 2;
            strcpy(de[0].name, ".");
            dirent_checksum_finalize(&de[0]);
            // ".."
            memset(&de[1], 0, sizeof(dirent64_t));
            de[1].inode_no = ROOT_INO;
            de[1].type = 2;
            strcpy(de[1].name, "..");
            dirent_checksum_finalize(&de[1]);
        }
        if (fwrite(block, BS, 1, img) != 1) { fprintf(stderr, "Error writing data region\n"); goto done; }
    }

    printf("MiniVSFS image created successfully.\n");

done:
    free(block);
    fclose(img);
    return 0;
}
