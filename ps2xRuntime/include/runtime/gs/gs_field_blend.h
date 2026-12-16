#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

// MKSM: field rendering (SMODE2 INT and FFMD: interlaced, every line of the buffer read in each field). The game draws
// each field for its own set of TV lines: every other field half a line lower in its own vertices, which the TV puts
// between the lines of the field before. Shown one after the other at field height, the picture moved a line every
// frame. GsFieldBlend rebuilds the TV picture: the displayed field and the one shown before it are woven at twice the
// height, each on its own rows, and every row is blended with the rows around it ((above + 2 * row + below) / 4),
// which hides the combing of moving parts (PCSX2's "blend" deinterlacing). The field that goes on the top rows is the
// one of the order that combs least. A field is a displayed buffer (DISPFB: base, width, format and read origin): the
// host refresh is not locked to the game's fields, so a buffer shown again must not become its own previous field. A
// buffer held on screen longer than kHeldLatches presentations (a loading screen, a pause) is shown on its own, each
// row twice, instead of with the picture before it. The code is in gs_frontend.cpp.
struct GsFieldBlend
{
    std::vector<uint8_t> current;  // the displayed field: rows of width RGBA pixels
    std::vector<uint8_t> previous; // the field shown before it
    uint32_t width = 0;
    uint32_t height = 0;           // rows of a field
    uint64_t buffer = 0;           // the DISPFB register of the displayed field
    uint32_t fields = 0;           // how many of current and previous hold a field (0 to 2)
    uint32_t heldLatches = 0;      // presentations of the current field so far
    bool currentOnTop = true;      // current goes on the even (top) rows of the woven picture
    bool parityZeroOnTop = true;   // MKSM: fields with a parity: parity 0 on the top rows (learned, see apply)
    uint32_t contraryVotes = 0;    // MKSM: decisive combing comparisons in a row against parityZeroOnTop

    static constexpr uint32_t kHeldLatches = 12; // a quarter of a second at 50 fields a second
    static constexpr uint32_t kParityVotes = 8;  // MKSM: contrary decisive comparisons that swap the parity's rows

    static bool applies(uint64_t smode2)
    {
        return (smode2 & 3u) == 3u;
    }

    void reset()
    {
        fields = 0;
    }

    // pixels: the frame about to be shown, frameHeight rows of frameWidth RGBA pixels, from the buffer whose DISPFB is
    // displayBuffer. It becomes the rebuilt picture, twice as tall, when that fits in maxHeight rows (otherwise the
    // per-byte mean of the two fields at field height), and frameHeight is updated.
    // MKSM: parity is the field's parity when known (a backend that scans out each field, 0 or 1), -1 otherwise: the
    // order then follows it instead of each pair's combing, so moving pictures cannot swap it from field to field.
    void apply(std::vector<uint8_t> &pixels, uint32_t frameWidth, uint32_t &frameHeight, uint64_t displayBuffer,
               uint32_t maxHeight, int parity = -1);

    // MKSM: a field scanned out at twice the size by paraLLEl-GS's field-aware high-resolution scanout is already on
    // the frame's line grid, the other field's lines between its own: its own lines are its even rows. Keeping only
    // those makes it a field that apply() weaves as at 1x, at twice the width (the woven high-resolution picture).
    static void takeOwnRows(std::vector<uint8_t> &out, const uint8_t *pixels, uint32_t width, uint32_t &height)
    {
        const size_t rowBytes = size_t(width) * 4u;
        const uint32_t rows = (height + 1u) / 2u;
        out.resize(rowBytes * rows);
        for (uint32_t row = 0; row < rows; ++row)
            std::memcpy(out.data() + row * rowBytes, pixels + size_t(row) * 2u * rowBytes, rowBytes);
        height = rows;
    }
};
