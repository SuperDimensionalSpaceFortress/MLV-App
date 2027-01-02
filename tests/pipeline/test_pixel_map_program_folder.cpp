// FOCUS-MAP-CATALOG-FOLDER-MISMATCH-1: the decoder opens its pixel maps in the working folder, so a map beside the program is
// used only when the app has entered its program folder, whatever letters the path has.
#include "../common/minitest.h"
#include "../../platform/qt/ProgramFolder.h"

#include <QChar>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include <cstdlib>

extern "C" {
#include "../../src/mlv/llrawproc/pixelproc.h"
}

TEST(PixelMapProgramFolder, TheDecoderReadsAMapBesideAProgramWithChineseLetters)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid() && parent.isValid());
    const QString name = QString(QChar(0x4E2D)) + QChar(0x6587);
    ASSERT_TRUE(QDir(parent.path()).mkdir(name));
    const QString p = parent.filePath(name);
    {
        QFile map(p + QStringLiteral("/80000285_1808x1190.fpm"));
        ASSERT_TRUE(map.open(QIODevice::WriteOnly));
        ASSERT_TRUE(map.write("10 20\n30 40\n50 60\n") == 18);
    }

    const QString previous = QDir::currentPath();
    ASSERT_TRUE(QDir::setCurrent(w.path()));
    enterProgramFolder(p);

    // fpm_get_pattern has no pattern for this camera, so without the file there is no map at all (status 3).
    pixel_map focus = {};
    focus.type = PIX_FOCUS;
    int status = 0;
    prepare_focus_pixel_map(&focus, &status, 0x80000285u, 1808, 1190, 0, 0);
    const size_t count = focus.count;
    std::free(focus.pixels);
    QDir::setCurrent(previous);   // before the temporary folders are removed

    ASSERT_EQ(2, status);
    ASSERT_EQ(size_t(3), count);
}
