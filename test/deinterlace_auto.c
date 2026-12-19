/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation; either version 2.1 of the License, or
 * (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "filters/deint_auto.h"
#include "test_utils.h"

// --deinterlace=yes keeps the filter in the chain unconditionally and =no
// never inserts one, whatever the frame says. Those two modes are also what
// every explicit --vf=d3d12vpp setup uses, so they must not become hysteretic.
static void test_explicit_modes(void)
{
    for (int run = 0; run < 2; run++) {
        bool interlaced = run == 0;
        assert_true(mp_deint_filter_needed(1, interlaced, false, 0));
        assert_true(mp_deint_filter_needed(1, interlaced, true, 1000));
        assert_false(mp_deint_filter_needed(0, interlaced, false, 0));
        assert_false(mp_deint_filter_needed(0, interlaced, true, 0));
    }

    // Any other value than 1/-1 behaves like =no rather than inserting a
    // deinterlacer nobody asked for.
    assert_false(mp_deint_filter_needed(2, true, false, 0));
    assert_false(mp_deint_filter_needed(-2, true, false, 0));
}

// auto inserts on the first decoder-flagged frame.
static void test_auto_insert(void)
{
    assert_false(mp_deint_filter_needed(-1, false, false, 0));
    assert_true(mp_deint_filter_needed(-1, true, false, 0));
    // A flagged frame keeps the filter even in the middle of a long
    // progressive run (the run resets before the decision).
    assert_true(mp_deint_filter_needed(-1, true, true,
                                       MP_DEINT_AUTO_RELEASE_FRAMES - 1));
}

// Once inserted, the filter survives short progressive runs and is released
// only after MP_DEINT_AUTO_RELEASE_FRAMES consecutive unflagged frames.
static void test_auto_release_hysteresis(void)
{
    // A shot boundary or one misflagged frame must not churn the chain.
    assert_true(mp_deint_filter_needed(-1, false, true, 0));
    assert_true(mp_deint_filter_needed(-1, false, true, 1));
    assert_true(mp_deint_filter_needed(-1, false, true,
                                       MP_DEINT_AUTO_RELEASE_FRAMES - 1));

    // Exactly at the threshold the filter is released, and it stays out until
    // a frame is flagged again.
    assert_false(mp_deint_filter_needed(-1, false, true,
                                        MP_DEINT_AUTO_RELEASE_FRAMES));
    assert_false(mp_deint_filter_needed(-1, false, true,
                                        MP_DEINT_AUTO_RELEASE_FRAMES + 1));
    assert_false(mp_deint_filter_needed(-1, false, true, INT_MAX));
    assert_false(mp_deint_filter_needed(-1, false, false,
                                        MP_DEINT_AUTO_RELEASE_FRAMES));

    // Re-entry: a newly flagged frame inserts again immediately.
    assert_true(mp_deint_filter_needed(-1, true, false,
                                       MP_DEINT_AUTO_RELEASE_FRAMES));
}

int main(void)
{
    test_explicit_modes();
    test_auto_insert();
    test_auto_release_hysteresis();
    return 0;
}
