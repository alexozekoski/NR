// scan.h - localiza, dentro da imagem do nightreign.exe carregada na memoria, os pontos
// que o mod usa. Nada aqui depende de enderecos fixos: tudo e achado por nome/padrao,
// para continuar funcionando quando o jogo for atualizado.
//
// "img" aponta para a imagem mapeada (o HMODULE do jogo) e "va0" e o endereco que os
// ponteiros gravados dentro da imagem assumem para o RVA 0 (em execucao: o proprio HMODULE).
#pragma once
#include <cstdint>
#include <cstring>

namespace scan {

struct Section { uint32_t rva, vsize, flags; };

inline uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
inline uint16_t rd16(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return v; }
inline uint64_t rd64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }

// Le o cabecalho PE. Retorna o numero de secoes (0 se a imagem nao for um PE64 valido).
inline int sections(const uint8_t* img, Section* out, int maxOut, uint32_t* sizeOfImage) {
    if (rd16(img) != 0x5A4D) return 0;
    uint32_t pe = rd32(img + 0x3C);
    if (rd32(img + pe) != 0x00004550) return 0;
    if (rd16(img + pe + 24) != 0x20B) return 0;               // PE32+
    uint16_t n = rd16(img + pe + 6);
    uint16_t optSize = rd16(img + pe + 20);
    if (sizeOfImage) *sizeOfImage = rd32(img + pe + 24 + 56);
    const uint8_t* s = img + pe + 24 + optSize;
    int count = 0;
    for (uint16_t i = 0; i < n && count < maxOut; i++, s += 40) {
        out[count].vsize = rd32(s + 8);
        out[count].rva   = rd32(s + 12);
        out[count].flags = rd32(s + 36);
        count++;
    }
    return count;
}

const uint32_t SEC_EXEC  = 0x20000000;
const uint32_t SEC_WRITE = 0x80000000;

// Procura uma sequencia de bytes em [rva, rva+len). Retorna o RVA ou 0.
inline uint32_t findBytes(const uint8_t* img, uint32_t rva, uint32_t len,
                          const uint8_t* pat, uint32_t patLen, uint32_t startAfter = 0) {
    if (len < patLen) return 0;
    uint32_t i = (startAfter > rva) ? (startAfter - rva) : 0;
    for (; i + patLen <= len; i++) {
        if (img[rva + i] == pat[0] && memcmp(img + rva + i, pat, patLen) == 0) return rva + i;
    }
    return 0;
}

// Acha a entrada da tabela de passos (STEP) cujo nome e "name" (texto UTF-16).
// A tabela guarda pares { ponteiro da funcao, ponteiro do nome }.
// Retorna o RVA do campo "ponteiro da funcao" (0 se nao achar ou se for ambiguo).
inline uint32_t findStepSlot(const uint8_t* img, uint64_t va0, const char16_t* name, uint32_t nameChars) {
    Section sec[32]; uint32_t imgSize = 0;
    int n = sections(img, sec, 32, &imgSize);
    if (!n) return 0;
    const uint8_t* pat = (const uint8_t*)name;
    uint32_t patLen = (nameChars + 1) * 2;                     // inclui o terminador
    uint32_t found = 0; int hits = 0;
    for (int s = 0; s < n; s++) {
        if (sec[s].flags & (SEC_EXEC | SEC_WRITE)) continue;   // o texto fica em secao so-leitura
        uint32_t at = 0;
        while ((at = findBytes(img, sec[s].rva, sec[s].vsize, pat, patLen, at)) != 0) {
            uint64_t strVa = va0 + at;
            for (int d = 0; d < n; d++) {
                if (!(sec[d].flags & SEC_WRITE) || (sec[d].flags & SEC_EXEC)) continue;
                uint32_t beg = (sec[d].rva + 7) & ~7u, end = sec[d].rva + sec[d].vsize;
                for (uint32_t r = beg; r + 8 <= end; r += 8) {
                    if (rd64(img + r) == strVa && r >= sec[d].rva + 8) { found = r - 8; hits++; }
                }
            }
            at += 2;
        }
    }
    return hits == 1 ? found : 0;
}

// A partir do codigo de uma funcao, extrai o endereco (RVA) da variavel global lida por
// "mov reg,[rip+X]" seguido de "test reg,reg" - e assim que o jogo acessa o CSCamera.
inline uint32_t findGlobalLoad(const uint8_t* img, uint32_t fnRva, uint32_t maxLen, uint32_t imgSize) {
    for (uint32_t i = 0; i + 10 <= maxLen; i++) {
        const uint8_t* p = img + fnRva + i;
        if (p[0] != 0x48 || p[1] != 0x8B) continue;
        bool rcx = (p[2] == 0x0D && p[7] == 0x48 && p[8] == 0x85 && p[9] == 0xC9);   // mov rcx,[rip+X]; test rcx,rcx
        bool rdi = (p[2] == 0x3D);                                                   // mov rdi,[rip+X]
        if (!rcx && !rdi) continue;
        int32_t disp = (int32_t)rd32(p + 3);
        int64_t target = (int64_t)fnRva + i + 7 + disp;
        if (target > 0 && (uint64_t)target + 8 <= imgSize) return (uint32_t)target;
    }
    return 0;
}

inline bool ieq(const char* a, const char* b) {
    for (;; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return false;
        if (!x) return true;
    }
}

// Acha, na tabela de importacao, o campo que guarda o endereco de uma funcao importada
// (por ordinal ou por nome). Retorna o RVA do campo (0 se nao achar).
inline uint32_t findImportSlot(const uint8_t* img, const char* dll, uint16_t ordinal, const char* funcName) {
    uint32_t pe = rd32(img + 0x3C);
    uint32_t imgSize = rd32(img + pe + 24 + 56);
    uint32_t impRva = rd32(img + pe + 24 + 112 + 8);
    if (!impRva || impRva >= imgSize) return 0;
    for (const uint8_t* d = img + impRva; ; d += 20) {
        uint32_t ilt = rd32(d), nameRva = rd32(d + 12), iat = rd32(d + 16);
        if (!nameRva) break;
        if (nameRva >= imgSize || !ieq((const char*)img + nameRva, dll)) continue;
        if (!ilt) ilt = iat;
        for (uint32_t i = 0; ; i++) {
            uint64_t e = rd64(img + ilt + i * 8);
            if (!e) break;
            if (e >> 63) { if ((uint16_t)e == ordinal) return iat + i * 8; }
            else if (e + 2 < imgSize && strcmp((const char*)img + (uint32_t)e + 2, funcName) == 0) return iat + i * 8;
        }
    }
    return 0;
}

} // namespace scan
