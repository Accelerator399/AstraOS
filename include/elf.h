#ifndef ASTRA_ELF_H
#define ASTRA_ELF_H

#include "types.h"
#include "mm.h"

typedef struct elf_load_info {
    vaddr_t entry;
    vaddr_t phdr_va;
    uint16_t phent;
    uint16_t phnum;
    vaddr_t interp_base;
    vaddr_t brk_start;
    vaddr_t user_sp;
} elf_load_info_t;

int elf_load_binary(mm_struct_t *mm, const char *path, const char *cwd,
                    char *const argv[], char *const envp[],
                    elf_load_info_t *info);

#endif /* ASTRA_ELF_H */
