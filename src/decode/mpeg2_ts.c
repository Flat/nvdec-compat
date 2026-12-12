#include "mpeg2_ts.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TS_PACKET_BYTES = 188, UNBOUNDED_PES = 0, MAX_PES_HEADER = 264 };

struct pes {
    uint8_t header[MAX_PES_HEADER];
    size_t header_bytes;
    size_t header_size;
    size_t remaining;
    int unbounded;
};

/* Collect a PES header even when an adaptation field splits it over packets. */
static int pes_payload(struct pes *pes, const uint8_t **data, size_t *bytes)
{
    while (*bytes && pes->header_bytes < pes->header_size) {
        pes->header[pes->header_bytes++] = *(*data)++;
        --*bytes;
        if (pes->header_bytes == 9) {
            const uint8_t *h = pes->header;
            if (h[0] || h[1] || h[2] != 1 || (h[3] & 0xf0) != 0xe0 ||
                (h[6] & 0xc0) != 0x80)
                return -EINVAL;
            pes->header_size = 9 + h[8];
            size_t length = (h[4] << 8) | h[5];
            pes->unbounded = length == UNBOUNDED_PES;
            if (!pes->unbounded) {
                if (length < 3u + h[8])
                    return -EINVAL;
                pes->remaining = length - 3 - h[8];
            }
        }
    }
    if (!pes->unbounded && *bytes > pes->remaining)
        *bytes = pes->remaining;
    if (!pes->unbounded)
        pes->remaining -= *bytes;
    return 0;
}

/* This single-program sample carries one video PES stream. Select its PID from
 * a video PES start and then check continuity on that PID.
 */
int mpeg2_read_ts(const char *path, struct mpeg2_reader *reader)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return -errno;

    uint8_t packet[TS_PACKET_BYTES];
    struct pes pes = {0};
    int video_pid = -1, continuity = -1, rc = -EINVAL;
    size_t capacity = 0, got;
    while ((got = fread(packet, 1, sizeof packet, file)) == sizeof packet) {
        if (packet[0] != 0x47)
            goto done;
        int pid = ((packet[1] & 0x1f) << 8) | packet[2];
        int start = packet[1] & 0x40;
        unsigned control = (packet[3] >> 4) & 3;
        if (!(control & 1))
            continue;
        size_t offset = 4;
        if (control & 2)
            offset += 1 + packet[4];
        if (offset >= sizeof packet)
            goto done;
        const uint8_t *data = packet + offset;
        size_t bytes = sizeof packet - offset;
        if (video_pid < 0 && start && bytes >= 4 &&
            !data[0] && !data[1] && data[2] == 1 && (data[3] & 0xf0) == 0xe0)
            video_pid = pid;
        if (pid != video_pid)
            continue;
        if ((packet[1] & 0x80) || (packet[3] & 0xc0))
            goto done;
        int counter = packet[3] & 15;
        if (continuity == counter)
            continue;
        if (continuity >= 0 && counter != ((continuity + 1) & 15))
            goto done;
        continuity = counter;
        if (start) {
            if (pes.remaining || pes.header_bytes < pes.header_size)
                goto done;
            pes = (struct pes){ .header_size = 9 };
        }
        if (pes_payload(&pes, &data, &bytes))
            goto done;

        if (bytes > capacity - reader->size) {
            if (capacity > SIZE_MAX / 2) {
                rc = -EOVERFLOW;
                goto done;
            }
            capacity = capacity ? 2 * capacity : 4096;
            void *data_buffer = realloc(reader->data, capacity);
            if (!data_buffer) {
                rc = -ENOMEM;
                goto done;
            }
            reader->data = data_buffer;
        }
        if (bytes) {
            memcpy(reader->data + reader->size, data, bytes);
            reader->size += bytes;
        }
    }
    if (ferror(file))
        rc = -EIO;
    else if (!got && reader->size && !pes.remaining && pes.header_bytes == pes.header_size)
        rc = 0;
done:
    fclose(file);
    if (rc) {
        free(reader->data);
        *reader = (struct mpeg2_reader){0};
    }
    return rc;
}

struct bits {
    const uint8_t *data;
    size_t bytes, cursor;
    int truncated;
};

static unsigned bits_get(struct bits *bits, unsigned count)
{
    unsigned value = 0;
    for (unsigned i = 0; i < count; ++i) {
        size_t byte = bits->cursor / 8;
        if (byte >= bits->bytes) {
            bits->truncated = 1;
            return 0;
        }
        value = (value << 1) | ((bits->data[byte] >> (7 - bits->cursor % 8)) & 1);
        ++bits->cursor;
    }
    return value;
}

static void read_matrix(struct bits *bits, uint8_t matrix[64])
{
    static const uint8_t zigzag[64] = {
         0, 1, 8,16, 9, 2, 3,10, 17,24,32,25,18,11, 4, 5,
        12,19,26,33,40,48,41,34, 27,20,13, 6, 7,14,21,28,
        35,42,49,56,57,50,43,36, 29,22,15,23,30,37,44,51,
        58,59,52,45,38,31,39,46, 53,60,61,54,47,55,62,63
    };
    for (unsigned i = 0; i < 64; ++i)
        matrix[zigzag[i]] = bits_get(bits, 8);
}

static void read_sequence(struct mpeg2_reader *reader, struct bits *bits)
{
    static const uint8_t intra[64] = {
         8,16,19,22,26,27,29,34, 16,16,22,24,27,29,34,37,
        19,22,26,27,29,34,34,38, 22,22,26,27,29,34,37,40,
        22,26,27,29,32,35,40,48, 26,27,29,32,35,40,48,58,
        26,27,29,34,38,46,56,69, 27,29,35,38,46,56,69,83
    };
    nvdec_mpeg2_pic_s *sequence = &reader->sequence;
    reader->progressive_420 = reader->mpeg1;
    sequence->FrameWidth = bits_get(bits, 12);
    sequence->FrameHeight = bits_get(bits, 12);
    bits_get(bits, 27);
    bits_get(bits, 10);
    bits_get(bits, 1);
    memcpy(sequence->quant_mat_8x8intra, intra, sizeof intra);
    memset(sequence->quant_mat_8x8nonintra, 16, 64);
    if (bits_get(bits, 1))
        read_matrix(bits, sequence->quant_mat_8x8intra);
    if (bits_get(bits, 1))
        read_matrix(bits, sequence->quant_mat_8x8nonintra);
}

static int read_extension(struct mpeg2_reader *reader, struct mpeg2_picture *picture,
                          int have_picture, int *have_coding, struct bits *bits)
{
    nvdec_mpeg2_pic_s *setup = &picture->setup;
    switch (bits_get(bits, 4)) {
    case 1: {
        if (have_picture)
            return -EINVAL;
        bits_get(bits, 8);
        unsigned progressive = bits_get(bits, 1);
        unsigned chroma = bits_get(bits, 2);
        unsigned size_extension = bits_get(bits, 4);
        reader->progressive_420 = progressive && chroma == 1 && !size_extension;
        break;
    }
    case 3: {
        nvdec_mpeg2_pic_s *sequence = &reader->sequence;
        if (bits_get(bits, 1))
            read_matrix(bits, sequence->quant_mat_8x8intra);
        if (bits_get(bits, 1))
            read_matrix(bits, sequence->quant_mat_8x8nonintra);
        /* The firmware's 4:2:0 descriptor has only one matrix of each kind. */
        uint8_t chroma[64];
        if (bits_get(bits, 1)) {
            read_matrix(bits, chroma);
            if (memcmp(chroma, sequence->quant_mat_8x8intra, sizeof chroma))
                return -ENOTSUP;
        }
        if (bits_get(bits, 1)) {
            read_matrix(bits, chroma);
            if (memcmp(chroma, sequence->quant_mat_8x8nonintra, sizeof chroma))
                return -ENOTSUP;
        }
        if (have_picture) {
            memcpy(setup->quant_mat_8x8intra, sequence->quant_mat_8x8intra, 64);
            memcpy(setup->quant_mat_8x8nonintra, sequence->quant_mat_8x8nonintra, 64);
        }
        break;
    }
    case 8:
        if (!have_picture || *have_coding)
            return -EINVAL;
        for (unsigned i = 0; i < 4; ++i)
            setup->f_code[i] = bits_get(bits, 4);
        setup->intra_dc_precision = bits_get(bits, 2);
        setup->picture_structure = bits_get(bits, 2);
        setup->top_field_first = bits_get(bits, 1);
        setup->frame_pred_frame_dct = bits_get(bits, 1);
        setup->concealment_motion_vectors = bits_get(bits, 1);
        setup->q_scale_type = bits_get(bits, 1);
        setup->intra_vlc_format = bits_get(bits, 1);
        setup->alternate_scan = bits_get(bits, 1);
        unsigned repeat_first_field = bits_get(bits, 1);
        bits_get(bits, 1);  /* chroma_420_type */
        unsigned progressive_frame = bits_get(bits, 1);
        if (setup->picture_structure != 3 || repeat_first_field || !progressive_frame)
            return -ENOTSUP;
        *have_coding = 1;
        break;
    }
    return 0;
}

static size_t start_code(const uint8_t *data, size_t size, size_t offset)
{
    for (size_t i = offset; i + 3 < size; ++i)
        if (!data[i] && !data[i + 1] && data[i + 2] == 1)
            return i;
    return size;
}

int mpeg2_next_picture(struct mpeg2_reader *reader, struct mpeg2_picture *picture)
{
    int have_picture = 0, have_coding = 0;
    *picture = (struct mpeg2_picture){0};
    size_t pos = start_code(reader->data, reader->size, reader->cursor);
    while (pos < reader->size) {
        unsigned code = reader->data[pos + 3];
        int is_slice = code >= 1 && code <= 0xaf;
        if (have_picture && ((picture->slices && !is_slice) ||
                             code == 0 || code == 0xb3 || code == 0xb8 || code == 0xb7))
            break;
        size_t next = start_code(reader->data, reader->size, pos + 4);
        struct bits bits = { .data = reader->data + pos + 4, .bytes = next - pos - 4 };
        if (code == 0xb3)
            read_sequence(reader, &bits);
        else if (code == 0xb5) {
            if (reader->mpeg1)
                return -ENOTSUP;
            int rc = read_extension(reader, picture, have_picture, &have_coding, &bits);
            if (rc)
                return rc;
        } else if (code == 0) {
            if (!reader->progressive_420)
                return -ENOTSUP;
            picture->setup = reader->sequence;
            bits_get(&bits, 10);  /* temporal_reference */
            picture->setup.picture_coding_type = bits_get(&bits, 3);
            if (picture->setup.picture_coding_type < MPEG2_PICTURE_I ||
                picture->setup.picture_coding_type > MPEG2_PICTURE_B)
                return -ENOTSUP;
            if (reader->mpeg1) {
                nvdec_mpeg2_pic_s *setup = &picture->setup;
                setup->picture_structure = 3;
                setup->frame_pred_frame_dct = 1;
                bits_get(&bits, 16); /* vbv_delay */
                memset(setup->f_code, 15, sizeof setup->f_code);
                if (setup->picture_coding_type != MPEG2_PICTURE_I) {
                    setup->full_pel_fwd_vector = bits_get(&bits, 1);
                    setup->f_code[0] = setup->f_code[1] = bits_get(&bits, 3);
                    if (!setup->f_code[0])
                        return -EINVAL;
                }
                if (setup->picture_coding_type == MPEG2_PICTURE_B) {
                    setup->full_pel_bwd_vector = bits_get(&bits, 1);
                    setup->f_code[2] = setup->f_code[3] = bits_get(&bits, 3);
                    if (!setup->f_code[2])
                        return -EINVAL;
                }
                have_coding = 1;
            }
            have_picture = 1;
        } else if (is_slice) {
            if (!have_coding || !bits.bytes)
                return -EINVAL;
            if (!picture->slices)
                picture->slices = reader->data + pos;
            ++picture->setup.slice_count;
            picture->slice_bytes = (reader->data + next) - picture->slices;
        }
        if (bits.truncated)
            return -EINVAL;
        pos = next;
    }
    reader->cursor = pos;
    if (!have_picture)
        return 0;
    return picture->slices ? 1 : -EINVAL;
}

int mpeg2_fill_slices(const struct mpeg2_picture *picture, uint32_t *offsets,
                      size_t offset_capacity, uint8_t *stream, size_t stream_capacity)
{
    static const uint8_t eos[16] = { 0,0,1,0xb7,0,0,0,0, 0,0,1,0xb7,0,0,0,0 };
    size_t size = picture->slice_bytes;
    unsigned count = picture->setup.slice_count;
    if (size > INT_MAX - sizeof eos || size + sizeof eos > stream_capacity ||
        count >= offset_capacity)
        return -EOVERFLOW;
    size_t pos = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (pos == size)
            return -EINVAL;
        offsets[i] = pos;
        pos = start_code(picture->slices, size, pos + 4);
    }
    if (pos != size)
        return -EINVAL;
    offsets[count] = size;
    memcpy(stream, picture->slices, size);
    memcpy(stream + size, eos, sizeof eos);
    return size + sizeof eos;
}
