// Offline regression for the H.264 DecOut/source helpers used by NVDEC. No RM client or GPU is opened.
#include "../../vendor/nvenc/src/dec.h"
#include <assert.h>

static DecSource pts(int64_t value, int32_t scale, int64_t epoch)
{
    return (DecSource){ .pts_value = value, .pts_timescale = scale, .pts_epoch = epoch };
}

static void check_source(DecSource got, DecSource want)
{
    assert(got.pts_value == want.pts_value);
    assert(got.pts_timescale == want.pts_timescale);
    assert(got.pts_epoch == want.pts_epoch);
}

int main(void)
{
    H264Dec d = { 0 };
    DecOut out;

    // Progressive pictures retain their input PTS through the same FIFO used by h264dec_pop.
    const DecSource p0 = pts(1001, 30000, 4), p1 = pts(2002, 30000, 4);
    d.source = p0;
    h264dec_out_push(&d, (DecOut){ .surf = 3, .source = h264dec_source_for_output(&d, false) });
    d.source = p1;
    h264dec_out_push(&d, (DecOut){ .surf = 5, .source = h264dec_source_for_output(&d, false) });
    assert(h264dec_out_pop(&d, &out) && out.surf == 3); check_source(out.source, p0);
    assert(h264dec_out_pop(&d, &out) && out.surf == 5); check_source(out.source, p1);
    assert(!h264dec_out_pop(&d, &out));

    // A paired second field uses the first field's source PTS for the combined output surface.
    const DecSource top = pts(3003, 30000, 4), bottom = pts(3004, 30000, 4);
    d.fld.valid = true; d.fld.surf = 7; d.fld.source = top;
    d.source = bottom;
    const DecSource pair = h264dec_source_for_output(&d, true);
    check_source(pair, top);
    h264dec_out_push(&d, (DecOut){ .surf = 7, .source = pair });
    assert(h264dec_out_pop(&d, &out) && out.surf == 7); check_source(out.source, top);

    // A first field flushed as non-paired keeps its own timestamp and clears pending field state.
    const DecSource lone = pts(4004, 0, 0); // invalid timing remains non-matchable (timescale zero)
    d.fld.valid = true; d.fld.surf = 9; d.fld.top = 10; d.fld.bot = 11;
    d.fld.w = 1920; d.fld.h = 1080; d.fld.source = lone;
    assert(h264dec_take_field_out(&d, &out));
    assert(!d.fld.valid && out.surf == 9 && out.w == 1920 && out.h == 1080);
    h264dec_out_push(&d, out);
    assert(h264dec_out_pop(&d, &out) && out.surf == 9); check_source(out.source, lone);
    assert(!h264dec_take_field_out(&d, &out));
    return 0;
}
