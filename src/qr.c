#include "qr.h"

#include <string.h>

#define QR_MAX_VERSION 10
#define QR_MAX_CODEWORDS 346

static const int qr_ecc_per_block[QR_MAX_VERSION + 1] = {
    0, 10, 16, 26, 18, 24, 16, 18, 22, 22, 26
};
static const int qr_block_count[QR_MAX_VERSION + 1] = {
    0, 1, 1, 1, 2, 2, 4, 4, 4, 5, 5
};
static const int qr_data_codewords[QR_MAX_VERSION + 1] = {
    0, 16, 28, 44, 64, 86, 108, 124, 154, 182, 216
};
static const int qr_align_count[QR_MAX_VERSION + 1] = {
    0, 0, 2, 2, 2, 2, 2, 3, 3, 3, 3
};
static const int qr_align_pos[QR_MAX_VERSION + 1][3] = {
    {0, 0, 0}, {0, 0, 0}, {6, 18, 0}, {6, 22, 0}, {6, 26, 0}, {6, 30, 0},
    {6, 34, 0}, {6, 22, 38}, {6, 24, 42}, {6, 26, 46}, {6, 28, 50}
};

static unsigned char gf_exp[512];
static unsigned char gf_log[256];
static int gf_ready;

static void gf_init(void)
{
    int x = 1;

    if (gf_ready) {
        return;
    }
    for (int i = 0; i < 255; i++) {
        gf_exp[i] = (unsigned char)x;
        gf_log[x] = (unsigned char)i;
        x <<= 1;
        if (x & 0x100) {
            x ^= 0x11d;
        }
    }
    for (int i = 255; i < 512; i++) {
        gf_exp[i] = gf_exp[i - 255];
    }
    gf_ready = 1;
}

static unsigned char gf_mul(unsigned char a, unsigned char b)
{
    if (!a || !b) {
        return 0;
    }
    return gf_exp[gf_log[a] + gf_log[b]];
}

static void rs_generator(int degree, unsigned char *gen)
{
    int d = 0;

    memset(gen, 0, (size_t)degree + 1);
    gen[0] = 1;
    for (int i = 0; i < degree; i++) {
        unsigned char c = gf_exp[i];
        d++;
        for (int j = d; j > 0; j--) {
            gen[j] = (unsigned char)(gen[j - 1] ^ gf_mul(gen[j], c));
        }
        gen[0] = gf_mul(gen[0], c);
    }
}

static void rs_ecc(const unsigned char *data, int len, int degree,
                   unsigned char *out)
{
    unsigned char gen[31];
    unsigned char rem[30];

    rs_generator(degree, gen);
    memset(rem, 0, (size_t)degree);
    for (int i = 0; i < len; i++) {
        unsigned char factor = (unsigned char)(data[i] ^ rem[degree - 1]);
        for (int j = degree - 1; j > 0; j--) {
            rem[j] = (unsigned char)(rem[j - 1] ^ gf_mul(gen[j], factor));
        }
        rem[0] = gf_mul(gen[0], factor);
    }
    for (int i = 0; i < degree; i++) {
        out[i] = rem[degree - 1 - i];
    }
}

static void put_bits(unsigned char *buf, int *pos, unsigned int value, int n)
{
    for (int i = n - 1; i >= 0; i--) {
        if ((value >> i) & 1u) {
            buf[*pos >> 3] |= (unsigned char)(0x80 >> (*pos & 7));
        }
        (*pos)++;
    }
}

static int text_len_bits(int version)
{
    return version < 10 ? 8 : 16;
}

static int choose_version(int len)
{
    for (int v = 1; v <= QR_MAX_VERSION; v++) {
        int bits = 4 + text_len_bits(v) + 8 * len;
        if ((bits + 7) / 8 <= qr_data_codewords[v]) {
            return v;
        }
    }
    return -1;
}

static void place_finder(unsigned char m[][QR_MAX_SIZE],
                         unsigned char f[][QR_MAX_SIZE], int size,
                         int row, int col)
{
    for (int r = -1; r <= 7; r++) {
        for (int c = -1; c <= 7; c++) {
            int rr = row + r;
            int cc = col + c;

            if (rr < 0 || rr >= size || cc < 0 || cc >= size) {
                continue;
            }
            f[rr][cc] = 1;
            if (r >= 0 && r <= 6 && c >= 0 && c <= 6) {
                int dark = (r == 0 || r == 6 || c == 0 || c == 6 ||
                            (r >= 2 && r <= 4 && c >= 2 && c <= 4));
                m[rr][cc] = (unsigned char)dark;
            }
        }
    }
}

static void place_alignment(unsigned char m[][QR_MAX_SIZE],
                            unsigned char f[][QR_MAX_SIZE], int size,
                            int row, int col)
{
    for (int r = -2; r <= 2; r++) {
        for (int c = -2; c <= 2; c++) {
            int rr = row + r;
            int cc = col + c;

            if (rr < 0 || rr >= size || cc < 0 || cc >= size) {
                continue;
            }
            f[rr][cc] = 1;
            m[rr][cc] = (unsigned char)((r == 0 && c == 0) ||
                                       r == -2 || r == 2 || c == -2 || c == 2);
        }
    }
}

static unsigned int format_bits(int mask)
{
    unsigned int data = (unsigned int)mask;
    unsigned int rem = data << 10;

    for (int i = 4; i >= 0; i--) {
        if (rem & (1u << (i + 10))) {
            rem ^= 0x537u << i;
        }
    }
    return ((data << 10) | rem) ^ 0x5412u;
}

static unsigned int version_bits(int version)
{
    unsigned int rem = (unsigned int)version << 12;

    for (int i = 5; i >= 0; i--) {
        if (rem & (1u << (i + 12))) {
            rem ^= 0x1f25u << i;
        }
    }
    return ((unsigned int)version << 12) | rem;
}

static void draw_format(unsigned char m[][QR_MAX_SIZE], int size,
                        unsigned int bits)
{
    for (int i = 0; i <= 5; i++) {
        m[i][8] = (unsigned char)((bits >> i) & 1u);
    }
    m[7][8] = (unsigned char)((bits >> 6) & 1u);
    m[8][8] = (unsigned char)((bits >> 7) & 1u);
    m[8][7] = (unsigned char)((bits >> 8) & 1u);
    for (int i = 9; i < 15; i++) {
        m[8][14 - i] = (unsigned char)((bits >> i) & 1u);
    }
    for (int i = 0; i < 8; i++) {
        m[8][size - 1 - i] = (unsigned char)((bits >> i) & 1u);
    }
    for (int i = 8; i < 15; i++) {
        m[size - 15 + i][8] = (unsigned char)((bits >> i) & 1u);
    }
    m[size - 8][8] = 1;
}

static void draw_version(unsigned char m[][QR_MAX_SIZE], int size,
                         int version)
{
    unsigned int bits = version_bits(version);

    for (int i = 0; i < 18; i++) {
        unsigned char bit = (unsigned char)((bits >> i) & 1u);
        int a = size - 11 + i % 3;
        int b = i / 3;
        m[b][a] = bit;
        m[a][b] = bit;
    }
}

static int mask_dark(int mask, int r, int c)
{
    switch (mask) {
    case 0:
        return (r + c) % 2 == 0;
    case 1:
        return r % 2 == 0;
    case 2:
        return c % 3 == 0;
    case 3:
        return (r + c) % 3 == 0;
    case 4:
        return (r / 2 + c / 3) % 2 == 0;
    case 5:
        return (r * c) % 2 + (r * c) % 3 == 0;
    case 6:
        return ((r * c) % 2 + (r * c) % 3) % 2 == 0;
    default:
        return ((r + c) % 2 + (r * c) % 3) % 2 == 0;
    }
}

static int penalty_score(const unsigned char m[][QR_MAX_SIZE], int size)
{
    int score = 0;

    for (int r = 0; r < size; r++) {
        int run = 1;
        for (int c = 1; c < size; c++) {
            if (m[r][c] == m[r][c - 1]) {
                run++;
            } else {
                if (run >= 5) {
                    score += 3 + (run - 5);
                }
                run = 1;
            }
        }
        if (run >= 5) {
            score += 3 + (run - 5);
        }
    }
    for (int c = 0; c < size; c++) {
        int run = 1;
        for (int r = 1; r < size; r++) {
            if (m[r][c] == m[r - 1][c]) {
                run++;
            } else {
                if (run >= 5) {
                    score += 3 + (run - 5);
                }
                run = 1;
            }
        }
        if (run >= 5) {
            score += 3 + (run - 5);
        }
    }
    for (int r = 0; r + 1 < size; r++) {
        for (int c = 0; c + 1 < size; c++) {
            unsigned char v = m[r][c];
            if (m[r][c + 1] == v && m[r + 1][c] == v && m[r + 1][c + 1] == v) {
                score += 3;
            }
        }
    }
    for (int r = 0; r < size; r++) {
        for (int c = 0; c + 10 < size; c++) {
            int p1 = 1, p2 = 1;
            for (int i = 0; i < 7; i++) {
                int want = (i == 0 || i == 1 || i == 3 || i == 4 || i == 6);
                if (!!m[r][c + i] != want) {
                    p1 = 0;
                }
            }
            for (int i = 0; i < 4; i++) {
                if (m[r][c + 7 + i]) {
                    p1 = 0;
                }
            }
            for (int i = 0; i < 4; i++) {
                if (m[r][c + i]) {
                    p2 = 0;
                }
            }
            for (int i = 0; i < 7; i++) {
                int want = (i == 0 || i == 1 || i == 3 || i == 4 || i == 6);
                if (!!m[r][c + 4 + i] != want) {
                    p2 = 0;
                }
            }
            score += 40 * (p1 + p2);
        }
    }
    for (int c = 0; c < size; c++) {
        for (int r = 0; r + 10 < size; r++) {
            int p1 = 1, p2 = 1;
            for (int i = 0; i < 7; i++) {
                int want = (i == 0 || i == 1 || i == 3 || i == 4 || i == 6);
                if (!!m[r + i][c] != want) {
                    p1 = 0;
                }
            }
            for (int i = 0; i < 4; i++) {
                if (m[r + 7 + i][c]) {
                    p1 = 0;
                }
            }
            for (int i = 0; i < 4; i++) {
                if (m[r + i][c]) {
                    p2 = 0;
                }
            }
            for (int i = 0; i < 7; i++) {
                int want = (i == 0 || i == 1 || i == 3 || i == 4 || i == 6);
                if (!!m[r + 4 + i][c] != want) {
                    p2 = 0;
                }
            }
            score += 40 * (p1 + p2);
        }
    }
    {
        int dark = 0;
        int total = size * size;
        for (int r = 0; r < size; r++) {
            for (int c = 0; c < size; c++) {
                dark += m[r][c] ? 1 : 0;
            }
        }
        {
            int k = (dark * 20 - total * 10) / total;
            if (k < 0) {
                k = -k;
            }
            score += k * 10;
        }
    }
    return score;
}

int qr_generate(const char *text, unsigned char *modules, int *size)
{
    int len;
    int version;
    int size_;
    unsigned char data[QR_MAX_CODEWORDS];
    unsigned char blocks[QR_MAX_CODEWORDS];
    unsigned char ecc[QR_MAX_CODEWORDS];
    int block_len[QR_MAX_VERSION * 2];
    int block_data[QR_MAX_VERSION * 2];
    int block_ecc[QR_MAX_VERSION * 2];
    int bitpos = 0;
    int data_total;
    int ecc_len;
    int nblocks;
    int short_len;
    int num_long;
    int pos;
    unsigned char func[QR_MAX_SIZE][QR_MAX_SIZE];
    unsigned char base[QR_MAX_SIZE][QR_MAX_SIZE];
    unsigned char best[QR_MAX_SIZE][QR_MAX_SIZE];
    unsigned char trial[QR_MAX_SIZE][QR_MAX_SIZE];
    int best_score = -1;

    if (!text || !modules || !size) {
        return -1;
    }
    len = (int)strlen(text);
    if (len > QR_MAX_TEXT) {
        return -1;
    }
    gf_init();
    version = choose_version(len);
    if (version < 0) {
        return -1;
    }
    size_ = 17 + 4 * version;
    data_total = qr_data_codewords[version];
    ecc_len = qr_ecc_per_block[version];
    nblocks = qr_block_count[version];

    memset(data, 0, sizeof(data));
    put_bits(data, &bitpos, 0x4, 4);
    put_bits(data, &bitpos, (unsigned int)len, text_len_bits(version));
    for (int i = 0; i < len; i++) {
        put_bits(data, &bitpos, (unsigned char)text[i], 8);
    }
    {
        int cap = data_total * 8;
        int term = cap - bitpos;
        if (term > 4) {
            term = 4;
        }
        put_bits(data, &bitpos, 0, term);
        while (bitpos % 8) {
            put_bits(data, &bitpos, 0, 1);
        }
        for (int pad = 0xec; bitpos < cap; pad ^= 0xec ^ 0x11) {
            put_bits(data, &bitpos, (unsigned int)pad, 8);
        }
    }

    short_len = data_total / nblocks;
    num_long = data_total % nblocks;
    {
        int off = 0;
        for (int b = 0; b < nblocks; b++) {
            block_len[b] = short_len + (b >= nblocks - num_long ? 1 : 0);
            block_data[b] = off;
            block_ecc[b] = b * ecc_len;
            off += block_len[b];
        }
    }
    memset(blocks, 0, sizeof(blocks));
    memset(ecc, 0, sizeof(ecc));
    for (int b = 0; b < nblocks; b++) {
        memcpy(blocks + block_data[b], data + block_data[b],
               (size_t)block_len[b]);
        rs_ecc(data + block_data[b], block_len[b], ecc_len,
               ecc + block_ecc[b]);
    }
    memset(data, 0, sizeof(data));
    pos = 0;
    for (int i = 0; i <= short_len; i++) {
        for (int b = 0; b < nblocks; b++) {
            if (i < block_len[b]) {
                data[pos++] = blocks[block_data[b] + i];
            }
        }
    }
    for (int i = 0; i < ecc_len; i++) {
        for (int b = 0; b < nblocks; b++) {
            data[pos++] = ecc[block_ecc[b] + i];
        }
    }

    memset(func, 0, sizeof(func));
    memset(base, 0, sizeof(base));
    place_finder(base, func, size_, 0, 0);
    place_finder(base, func, size_, 0, size_ - 7);
    place_finder(base, func, size_, size_ - 7, 0);
    for (int i = 8; i < size_ - 8; i++) {
        func[6][i] = 1;
        func[i][6] = 1;
        base[6][i] = (unsigned char)(i % 2 == 0);
        base[i][6] = (unsigned char)(i % 2 == 0);
    }
    for (int a = 0; a < qr_align_count[version]; a++) {
        for (int b = 0; b < qr_align_count[version]; b++) {
            int r = qr_align_pos[version][a];
            int c = qr_align_pos[version][b];
            int last = qr_align_pos[version][qr_align_count[version] - 1];

            if ((r == 6 && c == 6) || (r == 6 && c == last) ||
                (r == last && c == 6)) {
                continue;
            }
            place_alignment(base, func, size_, r, c);
        }
    }
    for (int i = 0; i < 9; i++) {
        func[8][i] = 1;
        func[i][8] = 1;
    }
    for (int i = 0; i < 8; i++) {
        func[8][size_ - 1 - i] = 1;
    }
    for (int i = 0; i < 7; i++) {
        func[size_ - 1 - i][8] = 1;
    }
    func[size_ - 8][8] = 1;
    if (version >= 7) {
        for (int i = 0; i < 6; i++) {
            for (int j = 0; j < 3; j++) {
                func[i][size_ - 11 + j] = 1;
                func[size_ - 11 + j][i] = 1;
            }
        }
    }

    {
        int idx = 0;
        int total_bits = (data_total + ecc_len * nblocks) * 8;

        for (int right = size_ - 1; right >= 1; right -= 2) {
            if (right == 6) {
                right = 5;
            }
            for (int vert = 0; vert < size_; vert++) {
                int upward = ((right + 1) & 2) == 0;
                for (int j = 0; j < 2; j++) {
                    int x = right - j;
                    int y = upward ? size_ - 1 - vert : vert;

                    if (!func[y][x] && idx < total_bits) {
                        base[y][x] = (unsigned char)((data[idx >> 3] >>
                                     (7 - (idx & 7))) & 1);
                        idx++;
                    }
                }
            }
        }
    }

    for (int mask = 0; mask < 8; mask++) {
        int score;

        for (int r = 0; r < size_; r++) {
            for (int c = 0; c < size_; c++) {
                trial[r][c] = base[r][c];
                if (!func[r][c] && mask_dark(mask, r, c)) {
                    trial[r][c] ^= 1;
                }
            }
        }
        draw_format(trial, size_, format_bits(mask));
        if (version >= 7) {
            draw_version(trial, size_, version);
        }
        score = penalty_score(trial, size_);
        if (best_score < 0 || score < best_score) {
            best_score = score;
            memcpy(best, trial, sizeof(best));
        }
    }
    memcpy(modules, best, sizeof(best));
    *size = size_;
    return 0;
}
