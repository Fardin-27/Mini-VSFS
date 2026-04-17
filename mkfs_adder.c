// Build: gcc -O2 -std=c17 -Wall -Wextra mkfs_adder.c -o mkfs_adder

#define _FILE_OFFSET_BITS 64

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <getopt.h>
#include <sys/stat.h>
#include <inttypes.h>

#define BS 4096u
#define INODE_SIZE 128u
#define ROOT_INO 1u
#define DIRECT_MAX 12

uint64_t g_random_seed = 0;

// ===== On-disk structures (identical to builder) =====
#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint64_t total_blocks;
    uint64_t inode_count;
    uint64_t inode_bitmap_start;
    uint64_t inode_bitmap_blocks;
    uint64_t data_bitmap_start;
    uint64_t data_bitmap_blocks;
    uint64_t inode_table_start;
    uint64_t inode_table_blocks;
    uint64_t data_region_start;
    uint64_t data_region_blocks;
    uint64_t root_inode;
    uint64_t mtime_epoch;
    uint32_t flags;
    uint32_t checksum;
} superblock_t;
#pragma pack(pop)

#pragma pack(push,1)
typedef struct {
    uint16_t mode;
    uint16_t links;
    uint32_t uid;
    uint32_t gid;
    uint64_t size_bytes;
    uint64_t atime;
    uint64_t mtime;
    uint64_t ctime;
    uint32_t direct[12];
    uint32_t reserved_0;
    uint32_t reserved_1;
    uint32_t reserved_2;
    uint32_t proj_id;
    uint32_t uid16_gid16;
    uint64_t xattr_ptr;
    uint64_t inode_crc;
} inode_t;
#pragma pack(pop)

#pragma pack(push,1)
typedef struct {
    uint32_t inode_no;
    uint8_t  type;          // 1=file,2=dir
    char     name[58];
    uint8_t  checksum;      // XOR bytes 0..62
} dirent64_t;
#pragma pack(pop)

#define S_IFREG 0100000
#define S_IFDIR 0040000

// ===== CRC helpers (same as builder) =====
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
static inline void inode_crc_finalize(inode_t* ino){
    uint8_t tmp[INODE_SIZE]; memcpy(tmp, ino, INODE_SIZE);
    memset(&tmp[120], 0, 8);
    uint32_t c = crc32(tmp, 120);
    ino->inode_crc = (uint64_t)c;
}
static inline void dirent_checksum_finalize(dirent64_t* de) {
    const uint8_t* p = (const uint8_t*)de;
    uint8_t x = 0;
    for (int i = 0; i < 63; i++) x ^= p[i];
    de->checksum = x;
}

// ===== bitmap utils =====
static inline void set_bit(uint8_t *bitmap, int bit_num) {
    bitmap[bit_num / 8] |= (1u << (bit_num % 8));
}
static inline int  get_bit(uint8_t *bitmap, int bit_num) {
    return (bitmap[bit_num / 8] >> (bit_num % 8)) & 1;
}
static int find_first_free_bit(uint8_t *bitmap, int max_bits) {
    for (int i = 0; i < max_bits; i++) if (!get_bit(bitmap, i)) return i;
    return -1;
}

// ===== CLI =====
static void print_usage(const char *progname) {
    fprintf(stderr, "Usage: %s --input <input.img> --output <output.img> --file <filename>\n", progname);
}
static int parse_arguments(int argc, char **argv, char **input_name, char **output_name, char **file_name) {
    static struct option long_options[] = {
        {"input", required_argument, 0, 'i'},
        {"output", required_argument, 0, 'o'},
        {"file",   required_argument, 0, 'f'},
        {0,0,0,0}
    };
    *input_name=NULL; *output_name=NULL; *file_name=NULL;
    int opt, option_index=0;
    while ((opt = getopt_long(argc, argv, "", long_options, &option_index)) != -1) {
        switch (opt) {
            case 'i': *input_name = optarg; break;
            case 'o': *output_name = optarg; break;
            case 'f': *file_name  = optarg; break;
            default: return -1;
        }
    }
    if (!*input_name || !*output_name || !*file_name) return -1;
    return 0;
}

// ===== misc =====
static long get_file_size(const char *filename) {
    struct stat st;
    if (stat(filename, &st) == 0) return (long)st.st_size;
    return -1;
}
static int copy_file_content(const char *src_file, uint8_t *dest_buffer, size_t max_size) {
    FILE *f = fopen(src_file, "rb");
    if (!f) return -1;
    size_t bytes_read = fread(dest_buffer, 1, max_size, f);
    fclose(f);
    return (int)bytes_read;
}
static int find_free_dirent(dirent64_t *entries, int max_entries) {
    for (int i = 0; i < max_entries; i++) if (entries[i].inode_no == 0) return i;
    return -1;
}

int main(int argc, char **argv) {
    crc32_init();

    char *input_name, *output_name, *file_name;
    if (parse_arguments(argc, argv, &input_name, &output_name, &file_name) != 0) {
        print_usage(argv[0]); return 1;
    }

    long file_size = get_file_size(file_name);
    if (file_size < 0) {
        fprintf(stderr, "Error: Cannot access %s: %s\n", file_name, strerror(errno));
        return 1;
    }
    printf("Adding file %s (%ld bytes)\n", file_name, file_size);

    int blocks_needed = (int)((file_size + BS - 1) / BS);
    if (blocks_needed > DIRECT_MAX) {
        fprintf(stderr, "Error: File too large (max %d blocks = %d bytes)\n", DIRECT_MAX, DIRECT_MAX*BS);
        return 1;
    }

    FILE *input_img  = fopen(input_name,  "rb");
    if (!input_img)  { fprintf(stderr, "Error: open %s: %s\n", input_name, strerror(errno)); return 1; }
    FILE *output_img = fopen(output_name, "wb+");
    if (!output_img) { fprintf(stderr, "Error: create %s: %s\n", output_name, strerror(errno)); fclose(input_img); return 1; }

    uint8_t *block = (uint8_t*)malloc(BS);
    if (!block) { fprintf(stderr, "OOM\n"); fclose(input_img); fclose(output_img); return 1; }

    // ---- 0) superblock ----
    if (fread(block, BS, 1, input_img) != 1) { fprintf(stderr, "Error: read superblock\n"); goto done; }
    superblock_t *sb = (superblock_t *)block;
    if (sb->magic != 0x4D565346u) { fprintf(stderr, "Error: invalid magic\n"); goto done; }
    printf("FS: blocks=%" PRIu64 ", inodes=%" PRIu64 ", data=%" PRIu64 "..%" PRIu64 "\n",
           sb->total_blocks, sb->inode_count,
           sb->data_region_start, sb->data_region_start + sb->data_region_blocks - 1);
    fwrite(block, BS, 1, output_img);

    // ---- 1) inode bitmap ----
    if (fread(block, BS, 1, input_img) != 1) { fprintf(stderr, "Error: inode bitmap\n"); goto done; }
    int free_inode = find_first_free_bit(block, (int)sb->inode_count);
    if (free_inode < 0) { fprintf(stderr, "Error: no free inode\n"); goto done; }
    printf("Alloc inode #%d\n", free_inode + 1);
    set_bit(block, free_inode);
    fwrite(block, BS, 1, output_img);

    // ---- 2) data bitmap ----
    if (fread(block, BS, 1, input_img) != 1) { fprintf(stderr, "Error: data bitmap\n"); goto done; }
    uint32_t data_blocks[DIRECT_MAX] = {0};
    int blocks_allocated = 0;
    for (uint64_t i = 0; i < sb->data_region_blocks && blocks_allocated < blocks_needed; i++) {
        if (!get_bit(block, (int)i)) {
            data_blocks[blocks_allocated] = (uint32_t)(sb->data_region_start + i);
            set_bit(block, (int)i);
            ++blocks_allocated;
        }
    }
    if (blocks_allocated < blocks_needed) {
        fprintf(stderr, "Error: not enough free data blocks\n"); goto done;
    }
    fwrite(block, BS, 1, output_img);

    // ---- 3) inode table (create new inode; bump root links; CRCs) ----
    uint32_t inodes_per_block = BS / INODE_SIZE;  // 32
    uint32_t target_inode_block  = (uint32_t)free_inode / inodes_per_block;
    uint32_t target_inode_offset = (uint32_t)free_inode % inodes_per_block;

    time_t now = time(NULL);
    for (uint64_t i = 0; i < sb->inode_table_blocks; i++) {
        if (fread(block, BS, 1, input_img) != 1) { fprintf(stderr, "Error: inode table read\n"); goto done; }
        if (i == target_inode_block) {
            inode_t *inodes = (inode_t *)block;
            inode_t *newi   = &inodes[target_inode_offset];

            memset(newi, 0, sizeof(*newi));
            newi->mode = S_IFREG;
            newi->links = 1;
            newi->uid = newi->gid = 0;
            newi->size_bytes = (uint64_t)file_size;
            newi->atime = newi->mtime = newi->ctime = (uint64_t)now;
            for (int j=0;j<blocks_allocated;j++) newi->direct[j] = data_blocks[j];
            for (int j=blocks_allocated;j<12;j++) newi->direct[j] = 0;
            newi->proj_id = 17;
            inode_crc_finalize(newi);

            // Update root inode link count (+1) and mtime (directory touched)
            inode_t *root = &inodes[0];
            root->links++;
            root->mtime = (uint64_t)now;
            inode_crc_finalize(root);
        }
        fwrite(block, BS, 1, output_img);
    }

    // ---- 4) file data + add dirent into root's data block ----
    uint8_t *file_data = (uint8_t*)malloc((size_t)file_size > 0 ? (size_t)file_size : 1);
    if (!file_data) { fprintf(stderr, "OOM file buf\n"); goto done; }
    if (copy_file_content(file_name, file_data, (size_t)file_size) != file_size) {
        fprintf(stderr, "Error: read file %s\n", file_name);
        free(file_data); goto done;
    }

    int added_dirent_index = -1;

    for (uint64_t i = 0; i < sb->data_region_blocks; i++) {
        uint64_t current_block_no = sb->data_region_start + i;
        if (fread(block, BS, 1, input_img) != 1) { fprintf(stderr, "Error: data read\n"); free(file_data); goto done; }

        if (i == 0) {
            // add dirent in root directory block (first free slot)
            dirent64_t *entries = (dirent64_t *)block;
            int max_entries = BS / (int)sizeof(dirent64_t);
            int free_entry = find_free_dirent(entries, max_entries);
            if (free_entry >= 0) {
                entries[free_entry].inode_no = (uint32_t)(free_inode + 1); // 1-indexed
                entries[free_entry].type = 1;
                const char *base = strrchr(file_name, '/'); if (base) base++; else base = file_name;
                strncpy(entries[free_entry].name, base, 57);
                entries[free_entry].name[57] = '\0';
                dirent_checksum_finalize(&entries[free_entry]);
                added_dirent_index = free_entry;
            } else {
                fprintf(stderr, "Warning: no free directory entries; file will be unreachable from root\n");
            }
        }

        // write file blocks when we hit an allocated block
        int replaced = 0;
        for (int j = 0; j < blocks_allocated; j++) {
            if (current_block_no == data_blocks[j]) {
                memset(block, 0, BS);
                size_t off = (size_t)j * BS;
                size_t n   = (off + BS <= (size_t)file_size) ? BS : ((size_t)file_size - off);
                if (n > 0) memcpy(block, file_data + off, n);
                replaced = 1;
                break;
            }
        }

        fwrite(block, BS, 1, output_img);
    }
    free(file_data);

    // ---- 5) if we added a dirent, also grow root->size_bytes by one entry ----
    if (added_dirent_index >= 0) {
        off_t root_inode_block_off = (off_t)sb->inode_table_start * BS; // root inode is first entry
        // read the block we previously wrote, update size, recompute CRC, and write back
        if (fseeko(output_img, root_inode_block_off, SEEK_SET) == 0 &&
            fread(block, BS, 1, output_img) == 1) {

            inode_t *inodes = (inode_t*)block;
            if (inodes[0].mode == S_IFDIR) {
                uint64_t min_size = (uint64_t)(added_dirent_index + 1) * sizeof(dirent64_t);
                if (inodes[0].size_bytes < min_size) inodes[0].size_bytes = min_size;
                inode_crc_finalize(&inodes[0]);
                // write back
                if (fseeko(output_img, root_inode_block_off, SEEK_SET) == 0) {
                    fwrite(block, BS, 1, output_img);
                }
            }
        }
        // seek back to end for cleanliness (optional)
        fseeko(output_img, 0, SEEK_END);
    }

    printf("Done: %s -> %s\n", file_name, output_name);

done:
    free(block);
    fclose(input_img);
    fclose(output_img);
    return 0;
}
