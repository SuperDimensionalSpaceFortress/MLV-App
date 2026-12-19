// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r7 (adversary 8b07f68d A16): every (RAWC sampling, GUI stretch) pair the app can
// hold, judged by preview_evidence::stretchRefusal. tools/repo_hygiene/test_preview_presentation_runtime.py compares each
// admitted row against the producer's own display_dims (the exact oracle) and requires the two sizes to be equal.
//
// One row per pair: "ROW <sampling_x> <sampling_y> <h_index> <v_index> <skip_x3> <gui_x> <gui_y> <admitted>".
// The GUI pair is MainWindow::getHorizontalStretchFactor(false) / getVerticalStretchFactor(false) over the two combo
// indices, with and without MLVAPP_EXPERIMENTAL_DUALISO_SKIP_STRETCH_X3 (a factor of exactly 3 becomes 1).
// --no-gate admits every row: the rule before r7, which the test shows the producer disagrees with.
#include <cstdio>
#include <cstring>

#include "../../platform/qt/PreviewEvidenceStretch.h"

int main(int argc, char **argv)
{
    const bool noGate = argc > 1 && std::strcmp( argv[1], "--no-gate" ) == 0;
    const double h[] = { STRETCH_H_100, STRETCH_H_125, STRETCH_H_133, STRETCH_H_150,
                         STRETCH_H_167, STRETCH_H_175, STRETCH_H_180, STRETCH_H_200 };
    const double v[] = { STRETCH_V_100, STRETCH_V_167, STRETCH_V_300, STRETCH_V_033 };
    int rows = 0;
    int admitted = 0;
    for( int sx = 0; sx <= 12; ++sx )
    {
        for( int sy = 0; sy <= 12; ++sy )
        {
            // getMlvAspectRatio: float division, 0 when sampling_x is 0 (a clip with no RAWC reads 0 too)
            const float aspect = sx == 0 ? 0.0f : static_cast<float>( sy ) / static_cast<float>( sx );
            for( int hi = 0; hi < 8; ++hi )
            {
                for( int vi = 0; vi < 4; ++vi )
                {
                    for( int skip = 0; skip <= 1; ++skip )
                    {
                        double gx = h[hi];
                        if( vi == 3 ) gx *= 3.0;
                        if( skip && gx == 3.0 ) gx = 1.0;
                        const double gy = vi == 3 ? STRETCH_V_100 : v[vi];
                        const bool ok = noGate || preview_evidence::stretchRefusal( aspect, gx, gy ) == nullptr;
                        std::printf( "ROW %d %d %d %d %d %.17g %.17g %d\n", sx, sy, hi, vi, skip, gx, gy, ok ? 1 : 0 );
                        ++rows;
                        if( ok ) ++admitted;
                    }
                }
            }
        }
    }
    std::printf( "ORACLE_ROWS rows=%d admitted=%d\n", rows, admitted );
    return 0;
}
