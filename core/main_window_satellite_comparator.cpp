#include "main_window_satellite_comparator.h"

#include <MatFilesOperator.h>
#include <matio.h>

#include <QByteArray>
#include <QDesktopServices>
#include <QDomDocument>
#include <QFile>
#include <QFileDialog>
#include <QMessageBox>
#include <QPoint>
#include <QShortcut>
#include <QSpacerItem>
#include <QTextCodec>
#include <QTextStream>
#include <QUrl>
#include <QVariant>
#include <algorithm>
#include <cmath>
#include <limits>

#include "GeoPointFinder.h"
#include "MatFilesOperator.h"
#include "QApplication"
#include "QCheckBox"
#include "QDebug"
#include "QGraphicsPixmapItem"
#include "QGraphicsProxyWidget"
#include "QImageReader"
#include "cpl_conv.h"
#include "davis.h"
#include "google_maps_url_maker.h"
#include "health_ranges.h"
#include "icon_generator.h"
#include "image_utils.h"
#include "image_viewer.h"
#include "json_utils.h"
#include "layer_list.h"
#include "layer_roi_list.h"
#include "layer_search_results_list.h"
#include "least_square_solver.h"
#include "libs/gdal/x64/include/cpl_conv.h"
#include "libs/gdal/x64/include/gdal_priv.h"
#include "libs/gdal/x64/include/ogr_spatialref.h"
#include "libs/gdal/x64/include/ogrsf_frmts.h"
#include "libs/gdal/x64/include/tiff.h"
#include "matlab_app_controller.h"
#include "progress_informator.h"
#include "rgb_stretch.h"
#include "sam.cpp"
#include "satellite_xml_reader.h"
#include "system_utils.h"
#include "text_constants.h"
#include "ui_main_window_satellite_comparator.h"
#include "version.h"
#include "view_sync_manager.h"

bool isDataLoaded = false;

class PixelGeo {
public:
    PixelGeo(sad::geoTransform geo) {
        m_geo = geo;
        // Создаем проекцию UTM
        utmSrs.SetProjCS("UTM");
        utmSrs.SetWellKnownGeogCS("WGS84");  // DATUM из MTL.json
        utmSrs.SetUTM(m_geo.utmZone,
                      true);  // Северное - true или южное - false полушарие

        // Создаем целевую проекцию (WGS84)
        wgs84Srs.SetWellKnownGeogCS("WGS84");

        // Создаем преобразователь координат
        transformer = OGRCreateCoordinateTransformation(&utmSrs, &wgs84Srs);
    }

    ~PixelGeo() { OCTDestroyCoordinateTransformation(transformer); }

    void getGeoCoordinates(const int x, const int y, double &latitude,
                           double &longitude) {
        // Вычисляем координаты в проекции UTM
        double utmX = m_geo.ulX + x * m_geo.resX + y * 0;
        double utmY = m_geo.ulY + x * 0 + y * m_geo.resY;

        // Преобразуем UTM -> WGS84 (широта/долгота)
        double lon = utmX;
        double lat = utmY;
        if (!transformer->Transform(1, &lon, &lat)) {
            latitude = 0;
            longitude = 0;
            return;
        }

        latitude = lat;
        longitude = lon;
    }

private:
    sad::geoTransform m_geo;
    OGRSpatialReference utmSrs;
    OGRSpatialReference wgs84Srs;
    OGRCoordinateTransformation *transformer;
};

PixelGeo *base_pixel_geo;

QCPTextElement *title_satellite_name;
QVector<double> waves_landsat9 = {443, 482, 562, 655, 865, 1610, 2200};
QVector<double> waves_landsat9_5 = {443, 482, 562, 655, 865};
QVector<double> waves_sentinel_2a = {443, 493, 560, 665,  704,  740, 783,
                                     833, 865, 945, 1374, 1614, 2202};
QVector<double> waves_sentinel_2b = {442, 492, 559, 665,  704,  739, 780,
                                     833, 864, 943, 1377, 1610, 2186};
QVector<double> waves_sentinel_2c = {444, 489, 560, 666,  707,  741, 785,
                                     835, 866, 947, 1372, 1612, 2191};
QVector<double> waves_sentinel_2c_5 = {444, 489, 560, 666, 707,
                                       741, 785, 835, 866, 947};

QList<QColor> distinctColors = {
    QColor(255, 0, 0),    // Красный
    QColor(0, 255, 0),    // Зеленый
    QColor(0, 0, 255),    // Синий
    QColor(255, 0, 255),  // Пурпурный
    QColor(0, 255, 255),  // Бирюзовый
    QColor(255, 165, 0),  // Оранжевый
    QColor(128, 0, 128),  // Фиолетовый
    QColor(0, 128, 128),  // Темно-бирюзовый
    QColor(128, 128, 0),  // Оливковый
    QColor(0, 0, 0),      // Чёрный
};

ViewSyncManager *syncManager;
QVector<ImageViewer *> m_viewers;

uint16_t *dataCloudMask = nullptr;
uint16_t *dataCloudMask2 = nullptr;

int minNumInTimerowForGradient = 2;
int SENTINEL_BASELINE_OFFSET = 0;
int SENTINEL_BASELINE_Sen2Cor_OFFSET = 0;

namespace {

// Функция принимает объект QDateTime (например, дату съемки из метаданных)
bool isOffsetRequired(const QDateTime &imageDateTime) {
    // 1. Проверяем, что объект содержит корректные дату и время
    if (!imageDateTime.isValid() || imageDateTime.isNull()) {
        qWarning() << "Ошибка: Передан невалидный объект QDateTime!";
        return false;
    }

    // 2. Дата внедрения Baseline 04.00 (25 января 2022 года)
    // Используем Qt::UTC, так как метаданные Sentinel всегда в UTC
    QDateTime baselineDate(QDate(2022, 1, 25), QTime(0, 0, 0), Qt::UTC);

    // 3. Если дата снимка равна или позже базовой — офсет -1000 присутствует
    return imageDateTime >= baselineDate;
}

QString getSclClassName(uint8_t classValue) {
    // static гарантирует инициализацию карты только при первом вызове функции
    static const QMap<uint8_t, QString> sclClasses = {
        {0, "No data"},
        {1, "Saturated or defective"},
        {2, "Dark area pixels"},
        {3, "Cloud shadows"},
        {4, "Vegetation"},
        {5, "Not vegetated"},
        {6, "Water"},
        {7, "Unclassified"},
        {8, "Cloud medium probability"},
        {9, "Cloud high probability"},
        {10, "Thin cirrus"},
        {11, "Snow or ice"}};

    // Возвращаем имя класса, либо "Unknown value", если код некорректен
    return sclClasses.value(classValue, "Unknown value");
}

QColor randomNiceColor() {
    int h = QRandomGenerator::global()->bounded(360);
    int s = QRandomGenerator::global()->bounded(160, 256);
    int v = QRandomGenerator::global()->bounded(180, 256);

    return QColor::fromHsv(h, s, v);
}

void downsample_uint16(const uint16_t *input, uint16_t *output, const int width,
                       const int height) {
    int outWidth = width / 2;
    int outHeight = height / 2;

    for (int y = 0; y < outHeight; ++y) {
        for (int x = 0; x < outWidth; ++x) {
            // Среднее значение 2×2 пикселей
            int inX = x * 2;
            int inY = y * 2;

            uint32_t sum = 0;
            sum += input[inY * width + inX];
            sum += input[inY * width + (inX + 1)];
            sum += input[(inY + 1) * width + inX];
            sum += input[(inY + 1) * width + (inX + 1)];

            output[y * outWidth + x] = static_cast<uint16_t>(sum / 4);
        }
    }
}

void downsample_10m_to_60m_uint16(const uint16_t *input, uint16_t *output,
                                  const int width, const int height) {
    int outWidth = width / 6;
    int outHeight = height / 6;

    for (int y = 0; y < outHeight; ++y) {
        for (int x = 0; x < outWidth; ++x) {
            int inX = x * 6;
            int inY = y * 6;

            uint32_t sum = 0;
            for (int dy = 0; dy < 6; ++dy) {
                for (int dx = 0; dx < 6; ++dx) {
                    sum += input[(inY + dy) * width + (inX + dx)];
                }
            }

            output[y * outWidth + x] = static_cast<uint16_t>(sum / 36);
        }
    }
}

void downsample_20m_to_60m_uint16(const uint16_t *input, uint16_t *output,
                                  const int width, const int height) {
    int outWidth = width / 3;
    int outHeight = height / 3;

    for (int y = 0; y < outHeight; ++y) {
        for (int x = 0; x < outWidth; ++x) {
            int inX = x * 3;
            int inY = y * 3;

            uint32_t sum = 0;
            for (int dy = 0; dy < 3; ++dy) {
                for (int dx = 0; dx < 3; ++dx) {
                    sum += input[(inY + dy) * width + (inX + dx)];
                }
            }

            output[y * outWidth + x] = static_cast<uint16_t>(sum / 9);
        }
    }
}

void upsample_by_3_uint16(const uint16_t *input, uint16_t *output,
                          const int width, const int height) {
    int outWidth = width * 3;

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            uint16_t val = input[y * width + x];

            int outY = y * 3;
            int outX = x * 3;

            // 3×3 блок
            for (int dy = 0; dy < 3; ++dy) {
                for (int dx = 0; dx < 3; ++dx) {
                    output[(outY + dy) * outWidth + (outX + dx)] = val;
                }
            }
        }
    }
}

void copyQStringArray(const QString source[], QString destination[], int size) {
    for (int i = 0; i < size; ++i) {
        destination[i] = source[i];
    }
}

QStringList commonSortFilesByDateTime(const QStringList &unsortedFiles,
                                      const char splitter, const int index) {
    QStringList sortedScenes = unsortedFiles;

    std::sort(
        sortedScenes.begin(), sortedScenes.end(),
        [=](const QString &a, const QString &b) {
            QString dateStrA = a.split(splitter).value(index);
            QString dateStrB = b.split(splitter).value(index);
            QDate dateA = QDate::fromString(dateStrA.mid(0, 8), "yyyyMMdd");
            QDate dateB = QDate::fromString(dateStrB.mid(0, 8), "yyyyMMdd");
            return dateA < dateB;
        });
    return sortedScenes;
}

// Сортировка списка файлов Landsat по дате съёмки (4-й блок в имени файла)
QStringList sortLandsatFilesByDateTime(const QStringList &unsortedFiles) {
    return commonSortFilesByDateTime(unsortedFiles, '_', 3);
}

// Сортировка списка файлов Landsat по дате съёмки (4-й блок в имени файла)
QStringList sortSentinelFilesByDateTime(const QStringList &unsortedFiles) {
    return commonSortFilesByDateTime(unsortedFiles, '_', 2);
}

QString getPathToSentinelHeader(QWidget *context, const QString &satName) {
    qDebug() << satName;
    QString openSatMessage =
        QString("Открыть заголовочный файл %1").arg(satName);
    if (satName == satc::satellite_name_sentinel_2A_TOA) {
        qDebug() << "sentinel without atm correction file";
        return QFileDialog::getOpenFileName(context, openSatMessage, "",
                                            "файлы(MTD_MSIL1C.xml)");
    }
    return QFileDialog::getOpenFileName(context, openSatMessage, "",
                                        "файлы(MTD_MSIL2A.xml)");
}

sam::BandIndicesValues getBandsValues(const QVector<double> &waves,
                                      const QVector<double> &data,
                                      sad::SATELLITE_TYPE sat_type) {
    sam::BandIndicesValues biv;
    auto bi = sam::getBandsIndexes(sam::sk::SENTINEL);
    int blue_cw = 0;
    int green_cw = 0;
    int red_cw = 0;
    int nir1_cw = 0;
    int nir2_cw = 0;
    int swir1_cw = 0;
    int swir2_cw = 0;
    int swir3_cw = 0;

    switch (sat_type) {
        case sad::LANDSAT_9:
            break;
        case sad::LANDSAT_8:
            break;
        case sad::SENTINEL_2A:
            blue_cw = sad::sentinel_2A_central_wave_lengths[bi.blue];
            green_cw = sad::sentinel_2A_central_wave_lengths[bi.green];
            red_cw = sad::sentinel_2A_central_wave_lengths[bi.red];
            nir1_cw = sad::sentinel_2A_central_wave_lengths[bi.nir1];
            nir2_cw = sad::sentinel_2A_central_wave_lengths[bi.nir2];
            swir1_cw = sad::sentinel_2A_central_wave_lengths[bi.swir1];
            swir2_cw = sad::sentinel_2A_central_wave_lengths[bi.swir2];
            swir3_cw = sad::sentinel_2A_central_wave_lengths[bi.swir3];
            break;
        case sad::SENTINEL_2B:
            blue_cw = sad::sentinel_2B_central_wave_lengths[bi.blue];
            green_cw = sad::sentinel_2B_central_wave_lengths[bi.green];
            red_cw = sad::sentinel_2B_central_wave_lengths[bi.red];
            nir1_cw = sad::sentinel_2B_central_wave_lengths[bi.nir1];
            nir2_cw = sad::sentinel_2B_central_wave_lengths[bi.nir2];
            swir1_cw = sad::sentinel_2B_central_wave_lengths[bi.swir1];
            swir2_cw = sad::sentinel_2B_central_wave_lengths[bi.swir2];
            swir3_cw = sad::sentinel_2B_central_wave_lengths[bi.swir3];
            break;
        case sad::SENTINEL_2C:
            blue_cw = sad::sentinel_2C_central_wave_lengths[bi.blue];
            green_cw = sad::sentinel_2C_central_wave_lengths[bi.green];
            red_cw = sad::sentinel_2C_central_wave_lengths[bi.red];
            nir1_cw = sad::sentinel_2C_central_wave_lengths[bi.nir1];
            nir2_cw = sad::sentinel_2C_central_wave_lengths[bi.nir2];
            swir1_cw = sad::sentinel_2C_central_wave_lengths[bi.swir1];
            swir2_cw = sad::sentinel_2C_central_wave_lengths[bi.swir2];
            swir3_cw = sad::sentinel_2C_central_wave_lengths[bi.swir3];
            break;
        case sad::TIME_ROW_LANDSAT_COMBINATION:
            break;
        case sad::TIME_ROW_SENTINEL_COMBINATION:
            break;
        case sad::UNKNOWN_SATELLITE:
            break;
    }

    for (int i = 0; i < waves.size(); ++i) {
        if (waves[i] == blue_cw) {
            biv.blue = data[i];
        } else if (waves[i] == green_cw) {
            biv.green = data[i];
        } else if (waves[i] == red_cw) {
            biv.red = data[i];
        } else if (waves[i] == nir1_cw) {
            biv.nir1 = data[i];
        } else if (waves[i] == nir2_cw) {
            biv.nir2 = data[i];
        } else if (waves[i] == swir1_cw) {
            biv.swir1 = data[i];
        } else if (waves[i] == swir2_cw) {
            biv.swir2 = data[i];
        } else if (waves[i] == swir3_cw) {
            biv.swir3 = data[i];
        }
    }

    return biv;
}

void copyVectorsToClipboard(const double latitude, const double longitude,
                            const QVector<double> &col1,
                            const QVector<double> &col2) {
    if (col1.size() != col2.size()) {
        qWarning() << "Vectors have different sizes!";
        return;
    }

    QString text = QString("//latitude: %1\n//longitude: %2\n")
                       .arg(latitude)
                       .arg(longitude);
    for (int i = 0; i < col1.size(); ++i) {
        // Формат: значение1<TAB>значение2\n
        text +=
            QString::number(col1[i]) + " " + QString::number(col2[i]) + "\n";
    }

    QClipboard *clipboard = QApplication::clipboard();
    clipboard->setText(text);
}
// Начало растра результата в пиксельных координатах
// исходного снимка. Значение хранится как QPoint.
constexpr int kResultRasterOriginDataKey = 0x524F4901;
}  // end of namespace

// ─── Вспомогательные структуры/функции ────────────────────────────────────

static QString buildIndexDynamicsLegendTooltip() {
    return "<b>Градиент изменений по индексам</b><br><br>"
           "<span style='color: rgb(0, 100, 120);'>■</span> Растет<br>"
           "<span style='color: rgb(34, 139, 34);'>■</span> I — "
           "Стабильно<br>"
           "<span style='color: rgb(120, 200, 80);'>■</span> II — Слабое "
           "ухудшение<br>"
           "<span style='color: rgb(255, 215, 0);'>■</span> III — Умеренное "
           "ухудшение<br>"
           "<span style='color: rgb(255, 140, 0);'>■</span> IV — Сильное "
           "ухудшение<br>"
           "<span style='color: rgb(165, 42, 42);'>■</span> V — Очень сильное "
           "ухудшение<br>";
}

static QString dpGradientLabel(int index) {
    static const char *descriptions[] = {
        "стабильно / без спада", "спад 1 период подряд",
        "спад 2 периода подряд", "спад 3+ периода подряд"};
    if (index < 0 || index >= 4) return QString("DP %1").arg(index);
    return QString("DP %1 — %2")
        .arg(index)
        .arg(QString::fromUtf8(descriptions[index]));
}

static QString buildGradientLegendTooltipDP(
    const QVector<QColor> &gradientColors) {
    QString html =
        "<b>Градиент усыхания (DP)</b><br>"
        "<i>число подряд идущих периодов снижения NDVI</i><br><br>";
    const int count = qMin(4, gradientColors.size());
    for (int i = 0; i < count; ++i) {
        html += QString("<span style='color: rgb(%1,%2,%3)'>■</span> %4<br>")
                    .arg(gradientColors[i].red())
                    .arg(gradientColors[i].green())
                    .arg(gradientColors[i].blue())
                    .arg(dpGradientLabel(i));
    }
    return html;
}

struct GradientFitResult {
    double G = 0.0;   // наклон (Gradient)
    double b = 0.0;   // сдвиг
    double R2 = 0.0;  // коэффициент детерминации
    bool valid = false;
};

// Линейная регрессия y = G*x + b методом МНК
// x — Julian Days (double), y — значения NDVI или NDMI
static GradientFitResult fitLinear(const QVector<double> &x,
                                   const QVector<double> &y) {
    GradientFitResult res;
    int n = x.size();
    if (n < minNumInTimerowForGradient)
        return res;  // нужно минимум столько точек

    double sumX = 0, sumY = 0, sumXY = 0, sumX2 = 0;
    for (int i = 0; i < n; ++i) {
        sumX += x[i];
        sumY += y[i];
        sumXY += x[i] * y[i];
        sumX2 += x[i] * x[i];
    }
    double denom = n * sumX2 - sumX * sumX;
    if (qAbs(denom) < 1e-12) return res;

    res.G = (n * sumXY - sumX * sumY) / denom;
    res.b = (sumY - res.G * sumX) / n;

    // R²
    double meanY = sumY / n;
    double ssTot = 0, ssRes = 0;
    for (int i = 0; i < n; ++i) {
        double diff = y[i] - meanY;
        ssTot += diff * diff;
        double err = y[i] - (res.G * x[i] + res.b);
        ssRes += err * err;
    }
    res.R2 = (ssTot > 1e-12) ? (1.0 - ssRes / ssTot) : 0.0;
    res.valid = true;
    return res;
}

// Класс усыхания по градиенту NDMI согласно таблице из Технологической
// инструкции 3.2.1
static int classifyByNdmiGradient(double G, double R2) {
    if (R2 < 0.6) return -1;
    if (G > 0.00005) return 0;                    // Растет
    if (G >= -0.00005 && G <= 0.00005) return 1;  // I = Стабильно
    if (G >= -0.00010 && G < -0.00005) return 2;  // II
    if (G >= -0.00020 && G < -0.00010) return 3;  // III
    if (G >= -0.00040 && G < -0.00020) return 4;  // IV
    if (G < -0.00040) return 5;                   // V
    return -1;
}

// Класс усыхания по градиенту NDVI (на данным момент дублирует NDMI)
static int classifyByNdviGradient(double G, double R2) {
    return classifyByNdmiGradient(G, R2);
}

// Объединение классов NDVI и NDMI в итоговый класс.
// Логика:
// - если валиден только один индекс, используем его;
// - на ранних стадиях больший вес у NDMI;
// - на поздних стадиях больший вес у NDVI;
// - вес дополнительно масштабируется по качеству аппроксимации R².
static int combineGradientClasses(int cNdvi, double gNdvi, double r2Ndvi,
                                  int cNdmi, double gNdmi, double r2Ndmi) {
    Q_UNUSED(gNdvi)
    Q_UNUSED(gNdmi)

    const bool ndviOk = (cNdvi >= 0 && r2Ndvi >= 0.6);
    const bool ndmiOk = (cNdmi >= 0 && r2Ndmi >= 0.6);

    if (!ndviOk && !ndmiOk) return -1;
    if (ndviOk && !ndmiOk) return cNdvi;
    if (!ndviOk && ndmiOk) return cNdmi;

    // если оба показывают рост — рост
    if (cNdvi == 0 && cNdmi == 0) return 0;

    // если один рост, другой стабильность — считаем стабильностью
    if ((cNdvi == 0 && cNdmi == 1) || (cNdvi == 1 && cNdmi == 0)) return 1;

    // если один рост, а другой уже деградация — не даем росту "смазать"
    // проблему
    if (cNdvi == 0 && cNdmi >= 2) return cNdmi;
    if (cNdmi == 0 && cNdvi >= 2) return cNdvi;

    const int maxClass = qMax(cNdvi, cNdmi);

    double wNdmi = 0.5;
    double wNdvi = 0.5;

    // слабые классы: чуть больше доверяем NDMI
    if (maxClass <= 2) {
        wNdmi = 0.7;
        wNdvi = 0.3;
    }
    // средние: поровну
    else if (maxClass == 3) {
        wNdmi = 0.5;
        wNdvi = 0.5;
    }
    // тяжелые: чуть больше доверяем NDVI
    else {
        wNdmi = 0.3;
        wNdvi = 0.7;
    }

    wNdmi *= qMax(0.0, r2Ndmi - 0.6);
    wNdvi *= qMax(0.0, r2Ndvi - 0.6);

    if (wNdmi + wNdvi < 1e-12) return qMax(cNdvi, cNdmi);

    const double combined = (wNdmi * cNdmi + wNdvi * cNdvi) / (wNdmi + wNdvi);

    return qBound(0, qRound(combined), 5);
}

// Цвета классов по DP (аналог таблицы рис. 3.2)
static QColor dpClassColor(int dpClass) {
    switch (dpClass) {
        case 0:
            return QColor(0, 100, 120);  // Растет
        case 1:
            return QColor(34, 139, 34);  // Стабильно
        case 2:
            return QColor(120, 200, 80);  // Слабое ухудшение
        case 3:
            return QColor(255, 215, 0);  // Умеренное ухудшение
        case 4:
            return QColor(255, 140, 0);  // Сильное ухудшение
        case 5:
            return QColor(165, 42, 42);  // Очень сильное ухудшение
        default:
            return QColor(0, 0, 0, 0);
    }
}

static GeoTiffClassLegend buildDpGradientLegend() {
    GeoTiffClassLegend legend;
    static const char *labels[] = {"0 - Растет",
                                   "I - Стабильно",
                                   "II - Слабое ухудшение",
                                   "III - Умеренное ухудшение",
                                   "IV - Сильное ухудшение",
                                   "V - Очень сильное ухудшение"};
    for (int cls = 0; cls <= 5; ++cls) {
        legend.append({dpClassColor(cls), QString::fromUtf8(labels[cls])});
    }
    return legend;
}

MainWindowSatelliteComparator::MainWindowSatelliteComparator(
    const QString path2File, const int idContext)
    : QMainWindow(nullptr),
      ui(new Ui::MainWindowSatelliteComparator),
      m_scene(new QGraphicsScene),
      m_scene_cross_square_item(new CrossSquare(100)),
      m_dynamic_checkboxes_widget(nullptr),
      m_sat_comparator(new SatteliteComparator),
      m_is_image_created(false),
      m_is_bekas(false),
      m_scene_text_item_metric_value(new QGraphicsTextItem),
      bekas_window(nullptr),
      time_row_indexes_plot(new QCustomPlot_pro),
      m_speya_plot(new QCustomPlot_pro)

{
    ui->setupUi(this);
    isDataLoaded = false;
    m_lattitude = NAN;
    m_longitude = NAN;
    m_x_image = -1;
    m_y_image = -1;
    m_is_external_spectr = false;
    m_label_scene_coord = new QLabel;
    m_label_date_time = new QLabel;
    ui->statusbar->addPermanentWidget(m_label_scene_coord);
    ui->statusbar->addPermanentWidget(m_label_date_time);
    initUdpRpcConnection();
    setUpUi();
    QString app_title_version = "%1 %2 %3";
    setWindowTitle(app_title_version.arg(satc::app_name)
                       .arg(" ")
                       .arg(QString(VER_PRODUCTVERSION_STR)));
    gdal_start_driver();
    initSentinelStructs();
    initLandsatStructs();
    makeConnectsForMenuActions();
    addBaseItemsToScene();
    setUpPreviewPlot();
    connect(ui->graphicsView_satellite_image, SIGNAL(pointChanged(QPointF)),
            this, SLOT(cursorPointOnSceneChangedEvent(QPointF)));
    connect(ui->graphicsView_satellite_image, SIGNAL(sampleChanged(QPointF)),
            this, SLOT(samplePointOnSceneChangedEvent(QPointF)));
    ui->graphicsView_satellite_image->setUp(m_scene);
    setUpToolWidget();
    connect(ui->graphicsView_satellite_image,
            SIGNAL(roiPolygonAdded(const QString)), this,
            SLOT(add_roi_to_gui_list(const QString)));
    connect(this, SIGNAL(setROIpolygonFromRoute(QVector<QPoint>)),
            ui->graphicsView_satellite_image,
            SLOT(addPolygon(QVector<QPoint>)));
    connect(
        this,
        SIGNAL(setROIpolygonsFromRouteWithName(QVector<QPoint>, const QString)),
        ui->graphicsView_satellite_image,
        SLOT(addPolygonWithName(QVector<QPoint>, const QString)));

    connect(ui->widget_image_saturation_light_corrector,
            SIGNAL(slidersWereChanged()), SLOT(updateImage()));

    connect(ui->widget_image_saturation_light_corrector,
            &SlidersOfImageCorrector::stretchParamsChanged, this,
            &MainWindowSatelliteComparator::onStretchParamsChanged);

    connect(ui->action_SpectraClassifer, SIGNAL(triggered()), this,
            SLOT(sendSpectrToMatlab()));
    // Shortcut Escape — заморозить/разморозить обновление графиков
    m_toggle_mouse_tracking_shortcut =
        new QShortcut(QKeySequence(Qt::Key_Escape), this);
    connect(m_toggle_mouse_tracking_shortcut, &QShortcut::activated, this,
            &MainWindowSatelliteComparator::toggleMouseTracking);
    connect(&m_ac, SIGNAL(responseForCreatingImage()), this,
            SLOT(createImageWithAtmCorrecton()));  // action_sen2cor
    connect(&m_ac, SIGNAL(responseForLoadingSen2CorData()), this,
            SLOT(loadSentinelSen2Cor()));
    connect(&m_ac, SIGNAL(responseForLoadingSen2CorData_60m()), this,
            SLOT(loadSentinelSen2Cor_60m()));
    connect(&m_ac, SIGNAL(calculateStatisticSen2Cor_CATI()), this,
            SLOT(calculateSen2CorCATIaccuracy()));
    connect(&m_ac, SIGNAL(findBasePixels()), this, SLOT(basePixelAnalyzer()));
    connect(&m_ac, &AtmCorrectionMainWindow::responseForSavingCATItoGeoTiff,
            this, &MainWindowSatelliteComparator::saveCATIasGeoTiff);
    connect(static_cast<LayerRoiList *>(m_layer_roi_list),
            &LayerRoiList::classifyRoiByIndexes, this,
            &MainWindowSatelliteComparator::classify_roi_by_indexes);
    connect(&m_ac, &AtmCorrectionMainWindow::findBasePixelBySpeyaTOA, this,
            &MainWindowSatelliteComparator::choosePointBySpeyaTOA);
    loadViewStates();
    if (idContext != -1) {
        QTimer::singleShot(1000, this, [=]() {
            handleRestartedApplication(path2File, idContext);
        });
    }
    // openTiffAsLayer();
    //  WORK IN PROGRESS
}

MainWindowSatelliteComparator::~MainWindowSatelliteComparator() {
    saveViewStates();
    saveCheckedRoisToShapeFile();
    delete ui;
    gdal_close_driver();
}

void MainWindowSatelliteComparator::toggleMouseTracking() {
    m_mouse_tracking_enabled = !m_mouse_tracking_enabled;
    qDebug() << m_mouse_tracking_enabled << "- m_mouse_tracking_enabled";
    // Визуальная индикация в статус-баре
    if (m_mouse_tracking_enabled) {
        ui->statusbar->showMessage(tr("Обновление графиков: ВКЛ"), 2000);
    } else {
        ui->statusbar->showMessage(
            tr("Обновление графиков: ОТКЛ (Esc для включения)"), 0);
    }
}

void MainWindowSatelliteComparator::openLandsat9HeaderData() {
    m_satelite_type = sad::LANDSAT_9;
    openCommonLandsatHeaderData(satc::satellite_name_landsat_9);
}

void MainWindowSatelliteComparator::openLandsat8HeaderData() {
    m_satelite_type = sad::LANDSAT_8;
    openCommonLandsatHeaderData(satc::satellite_name_landsat_8);
}

void MainWindowSatelliteComparator::openSentinel2_l2a_HeaderData(
    QString headerName) {
    if (headerName.isEmpty()) {
        headerName = QFileDialog::getOpenFileName(
            this, tr("Открыть заголовочный файл Sentinel-2"), QString(),
            tr("MTD_MSIL2A.xml (MTD_MSIL2A.xml);;XML files (*.xml)"));
    }

    if (headerName.isEmpty()) return;

    const QString spacecraftName =
        satc::extractSpacecraftName(headerName).trimmed().toUpper();

    QString satelliteName;

    if (spacecraftName == satc::satellite_name_sentinel_2A) {
        m_satelite_type = sad::SENTINEL_2A;
        satelliteName = satc::satellite_name_sentinel_2A;
    } else if (spacecraftName == satc::satellite_name_sentinel_2B) {
        m_satelite_type = sad::SENTINEL_2B;
        satelliteName = satc::satellite_name_sentinel_2B;
    } else if (spacecraftName == satc::satellite_name_sentinel_2C) {
        m_satelite_type = sad::SENTINEL_2C;
        satelliteName = satc::satellite_name_sentinel_2C;
    } else {
        m_satelite_type = sad::UNKNOWN_SATELLITE;

        QMessageBox::warning(
            this, tr("Sentinel-2"),
            tr("Не удалось определить платформу Sentinel-2.\n"
               "Выберите исходный файл MTD_MSIL2A.xml продукта L2A.\n\n"
               "Значение SPACECRAFT_NAME: %1")
                .arg(spacecraftName));

        return;
    }

    qDebug() << "Sentinel platform detected:" << spacecraftName;

    openCommonSentinelHeaderData(satelliteName, headerName);
}

void MainWindowSatelliteComparator::openBekasSpectraData() {
    bekas_window = new UasvViewWindow;
    bekas_window->setWindowTitle(satc::app_name);
    bekas_window->setAttribute(Qt::WA_DeleteOnClose);
    connect(
        bekas_window,
        SIGNAL(
            sendSampleForSatelliteComparator(QVector<double>, QVector<double>)),
        this,
        SLOT(processBekasDataForComparing(QVector<double>, QVector<double>)));
    bekas_window->setUDPobj(m_rpc);
    bekas_window->show();
}

void MainWindowSatelliteComparator::openTimeRowData() {
    if (isDataLoaded) {
        restartApplication("", 3);
        return;
    }
    QString dir = QFileDialog::getExistingDirectory(
        this, "Выберите папку c временным рядом", QDir::homePath());
    QDir directory(dir);
    QStringList subdirs =
        directory.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    qDebug() << "before sorting by date time" << subdirs;
    if (subdirs.empty()) return;

    QStringList landsat_subdirs;
    QStringList sentinel_subdirs;

    for (const auto &subdir : qAsConst(subdirs)) {
        if (subdir.contains("S2B") || subdir.contains("S2A") ||
            subdir.contains("S2C")) {
            sentinel_subdirs.append(subdir);
        } else if (subdir.contains("LC09") || subdir.contains("LC08")) {
            landsat_subdirs.append(subdir);
        }
    };

    if (!landsat_subdirs.empty() && !sentinel_subdirs.empty()) {
        uts::showWarnigMessage(
            "Данные с разных спутников",
            "В папке могут быть изображения только для одного типа спутника.");
        return;
    }
    if (landsat_subdirs.empty() && sentinel_subdirs.empty()) {
        uts::showWarnigMessage("Нет данных", "Данные отсутсвуют");
        return;
    }
    deleteTimeRowData();
    QVector<sad::LANDSAT_METADATA_FILE> meta_datas;
    QVector<QString> date_time_row_stamps;

    if (!landsat_subdirs.empty()) {
        m_satelite_type = sad::TIME_ROW_LANDSAT_COMBINATION;
        subdirs = sortLandsatFilesByDateTime(landsat_subdirs);
        qDebug() << "landsat after sorting by date time" << subdirs;
        ProgressInformator pi(this, msg::kLoadLandSatTimeRowTask);
        QApplication::processEvents();
        //!!!!! FILTER SUBDIRS
        title_satellite_name->setText("Временной ряд LandSat");
        m_time_row.resize(subdirs.size());
        m_time_row_geo.resize(m_time_row.size());
        m_time_row_qa_mask.resize(m_time_row.size());
        for (int i = 0; i < m_time_row.size(); ++i) {
            sad::LANDSAT_METADATA_FILE landsat_metadata;
            sad::geoTransform gt;
            m_time_row[i] = getDataFromJsonForLandsat8_9_TimeRow(
                directory.absolutePath() + "/" + subdirs[i] + "/" + subdirs[i] +
                    "_MTL.json",
                landsat_metadata, gt);
            sad::QA_MASK_DATA qa_mask;
            qa_mask.file_name = directory.absolutePath() + "/" + subdirs[i] +
                                "/" + subdirs[i] + "_QA_PIXEL.TIF";
            qa_mask.data =
                readTiff(qa_mask.file_name, qa_mask.width, qa_mask.height);
            //            qDebug() << "mask_widht -- mask_height: " <<
            //            qa_mask.width
            //                     << qa_mask.height << qa_mask.file_name;
            m_time_row_qa_mask[i] = qa_mask;

            meta_datas.push_back(landsat_metadata);
            date_time_row_stamps.push_back(
                landsat_metadata.image_attributes.date_acquired);
            m_time_row_geo[i] = gt;
        }

    } else {
        m_satelite_type = sad::TIME_ROW_SENTINEL_COMBINATION;
        subdirs = sortSentinelFilesByDateTime(sentinel_subdirs);
        qDebug() << "sentinel time row after sorting by date time" << subdirs;
        ProgressInformator pi(this, msg::kLoadSentinelTimeRowTask);
        QApplication::processEvents();
        title_satellite_name->setText("Временной ряд Sentinel");
        // WORK IN PROGRESS (WIP)
        m_time_row.resize(subdirs.size());
        m_time_row_geo.resize(m_time_row.size());
        m_time_row_qa_mask.resize(m_time_row.size());

        for (int i = 0; i < m_time_row.size(); ++i) {
            sad::SENTINEL_METADATA sentinel_metadata;
            sad::geoTransform gt;
            m_time_row[i] = getDataForSentinel_TimeRow(
                directory.absolutePath() + "/" + subdirs[i] + "/MTD_MSIL2A.xml",
                sad::SENTINEL_2A, sentinel_metadata, gt);
            m_time_row_sentinel_metadatas.push_back(sentinel_metadata);

            /*sad::QA_MASK_DATA qa_mask;
            qa_mask.file_name = directory.absolutePath() + "/" + subdirs[i]+"/"
            +  subdirs[i] + "_QA_PIXEL.TIF"; qa_mask.data =
            readTiff(qa_mask.file_name,qa_mask.width,qa_mask.height);
            //qDebug()<<"mask_widht -- mask_height:
            "<<qa_mask.width<<qa_mask.height; m_time_row_qa_mask[i] = qa_mask;*/

            sad::QA_MASK_DATA qa_mask;
            const QString sceneRoot =
                directory.absolutePath() + "/" + subdirs[i];

            qa_mask.file_name = sceneRoot;
            qa_mask.data =
                loadMaskForSentinel(qa_mask.width, qa_mask.height, sceneRoot);

            qa_mask.scl_file_name = sceneRoot;
            qa_mask.scl_data = loadSCLForSentinel(
                qa_mask.scl_width, qa_mask.scl_height, sceneRoot);

            qDebug() << "cloud mask width -- height:" << qa_mask.width
                     << qa_mask.height;
            qDebug() << "scl mask width -- height:" << qa_mask.scl_width
                     << qa_mask.scl_height;

            m_time_row_qa_mask[i] = qa_mask;
            date_time_row_stamps.push_back(
                sentinel_metadata.image_attributes.date_acquired);
            qDebug() << "Date time row stamp: "
                     << sentinel_metadata.image_attributes.date_acquired;

            qDebug() << QString(
                            "######## load image^. Number of its bands = %1")
                            .arg(m_time_row[i].size());
            m_time_row_geo[i] = gt;
        }
    }

    base_pixel_geo = new PixelGeo(m_time_row_geo[0]);

    // Будем добавлять график, если его не хватает для новых временных точек
    while (m_time_row.size() > m_preview_plot->graphCount()) {
        m_preview_plot->addGraph();
    };  //
    for (int i = 0; i < m_preview_plot->graphCount(); i++) {
        if (i < distinctColors.size()) {
            distinctColors.append(randomNiceColor());
        }
        m_preview_plot->graph(i)->setPen(QColor(distinctColors[i]));
    }
    m_preview_plot->legend->setVisible(false);
    QStringList gui_available_bands;
    for (int j = 0; j < m_time_row[0].size(); ++j) {
        gui_available_bands << m_time_row[0][j].gui_name;
    };
    if (m_dynamic_checkboxes_widget) {
        m_dynamic_checkboxes_widget->clear();
        delete m_dynamic_checkboxes_widget;
    }
    m_dynamic_checkboxes_widget = new DynamicCheckboxWidget(
        gui_available_bands, ui->verticalLayout_satellite_bands);
    m_dynamic_checkboxes_widget->setInitialCheckBoxesToggled({1, 2, 3});
    ui->statusbar->showMessage("");
    m_is_image_created = true;
    m_scene_cross_square_item->setVisible(true);

    change_bands_and_show_image(m_time_row[0]);  // NEED REFACTORING

    syncManager = new ViewSyncManager;

    auto imgs = get_cropedImages_for_time_row(m_time_row, m_satelite_type);

    for (int i = 0; i < imgs.size(); ++i) {
        ImageViewer *viewer = new ImageViewer;
        m_viewers.push_back(viewer);
        QPixmap pixmap = QPixmap::fromImage(imgs[i]);
        viewer->setImage(pixmap);
        viewer->resize(400, 400);
        viewer->connectSync(syncManager);

        QString date = date_time_row_stamps[i];
        int r = distinctColors[i].red();
        int g = distinctColors[i].green();
        int b = distinctColors[i].blue();
        QIcon icon = iut::createIcon(r, g, b, QSize(25, 25));

        QWidget *container = new QWidget(viewer);

        QHBoxLayout *layout = new QHBoxLayout(container);

        // Иконка
        QLabel *iconLabel = new QLabel;
        iconLabel->setPixmap(icon.pixmap(25, 25));
        layout->addWidget(iconLabel);

        // Текст
        QLabel *textLabel = new QLabel(date);
        QFont font("Arial", 12);
        textLabel->setFont(font);
        textLabel->setStyleSheet("color: white;");
        layout->addWidget(textLabel);

        // Стиль контейнера: полупрозрачный тёмный фон
        container->setStyleSheet(
            "background-color: rgba(0, 0, 0, 150); border-radius: 3px;");
        container->setLayout(layout);
    }

    QGridLayout *layout = new QGridLayout;
    int row = 0, col = 0;
    for (int i = 0; i < m_viewers.size(); ++i) {
        layout->addWidget(m_viewers[i], row, col);
        col++;
        if (col == 3) {
            col = 0;
            row++;
        }
    }
    m_time_row_widget.setLayout(layout);
    m_time_row_widget.setWindowTitle("Временной ряд");

    m_time_row_widget.show();
    ui->graphicsView_satellite_image->setIsSignal(true);
    isDataLoaded = true;
}

void MainWindowSatelliteComparator::findAreasUsingSelectedMetric() {
    QColor color = QColorDialog::getColor(Qt::white, this, "Выберите цвет");

    if (!color.isValid()) {
        uts::showOperationWasCancelled();
        return;
    }

    QString message = QString(msg::kFindProcessIsRunning)
                          .arg(m_comboBox_calculation_method->currentText());
    ProgressInformator progress_info(this, message);
    paintSamplePoints(color);
    progress_info.close();
}

void MainWindowSatelliteComparator::centerSceneOnCrossSquare() {
    ui->graphicsView_satellite_image->centerOn(m_scene_cross_square_item);
    ui->graphicsView_satellite_image->setTransform(QTransform());
}

void MainWindowSatelliteComparator::cursorPointOnSceneChangedEvent(
    QPointF pos) {
    if (!m_mouse_tracking_enabled) return;

    if (m_satelite_type == sad::TIME_ROW_LANDSAT_COMBINATION) {
        cursorPointOnSceneChangedEventTimeRow(pos, true);
        return;
    } else if (m_satelite_type == sad::TIME_ROW_SENTINEL_COMBINATION) {
        cursorPointOnSceneChangedEventTimeRow(pos, false);
        return;
    }
    QVector<double> data;
    QVector<double> waves;
    QVector<double> sample;
    QVector<double> trimmed_satellite_data;

    const QString x_y = "x: %1   y:%2";
    QString x_y_message = x_y.arg(QString::number(pos.x(), 'f', 0),
                                  QString::number(pos.y(), 'f', 0));
    m_label_scene_coord->setText(x_y_message);

    if (m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_8 ||
        m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_9) {
        data = getLandsat8Ksy(pos.x(), pos.y());
    } else if (m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2A ||
               m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2B ||
               m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2C) {
        auto w_k = getSentinelKsy(pos.x(), pos.y());
        data = w_k.second;
        waves = w_k.first;
        if (m_sentinel_sample.empty()) {
            sample = data;  // TEMPORARY
        } else {
            sample = m_sentinel_sample;
        }
        trimmed_satellite_data = data;
        auto bv = getBandsValues(waves, data, m_satelite_type);

        // clang-format off
       /* qDebug() << "blue_cw" << blue_cw  <<blue_value;
        qDebug() << "red_cw"  << red_cw   <<red_value;
        qDebug() << "nir1_cw" << nir1_cw  <<nir1_value;
        qDebug() << "swir2" << swir3_cw <<swir3_value;
        qDebug() << "----------------------";*/
        // clang-format on

        double dswi = sam::calculateDSWI(bv.nir1, bv.green, bv.swir2, bv.red);
        double evi = sam::calculateEVI(bv.nir1, bv.red, bv.blue);
        double ndvi = sam::calculateNDVI(bv.nir1, bv.red);
        double ndmi = sam::calculateNDMI(bv.nir1, bv.swir2);
        double NBR = sam::calculateNBR(bv.nir2, bv.swir3);
        double NDSWIR = sam::calculateNDSWIR(bv.nir2, bv.swir2);

        m_spectralWidget->setIndices({
            {sam::kSpectralIndexNDVI, ndvi},
            {{sam::kSpectralIndexNDMI}, {ndmi}},
            {{sam::kSpectralIndexDSWI}, {dswi}},
            {sam::kSpectralIndexEVI, evi},
            {sam::kSpectralIndexNBR, NBR},
            {sam::kSpectralIndexNDSWIR, NDSWIR},
        });
    }
    if (data.empty()) {
        return;
    }

    if (m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_8 ||
        m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_9) {
        if (data.size() != (int)LANDSAT_BANDS_NUMBER - 4) {
            qDebug() << "ERROR SIZE:" << data.size();
            return;
        }
        if (m_is_bekas) {
            sample = m_bekas_sample;
            waves = waves_landsat9_5;
            size_t elems_to_copy = std::min(static_cast<size_t>(data.size()),
                                            static_cast<size_t>(5));
            trimmed_satellite_data =
                data.mid(0, static_cast<int>(elems_to_copy));
        } else {
            sample = m_landsat9_sample;
            waves = waves_landsat9;
            trimmed_satellite_data = data;
        }
    } else if (m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2A ||
               m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2B ||
               m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2C) {
        if (m_is_bekas) {
            QVector<double> cutted_data;
            QVector<double> c_waves;
            for (int i = 0; i < m_bekas_sample.size(); ++i) {
                c_waves.push_back(m_sentinel_data[i].central_wave_length);
                cutted_data.push_back(data[i]);
            }
            waves = c_waves;
            trimmed_satellite_data = cutted_data;
            sample = m_bekas_sample;
        } else {
            QVector<double> c_waves;
            for (int i = 0; i < m_sentinel_data.size(); ++i) {
                c_waves.push_back(m_sentinel_data[i].central_wave_length);
            }
            sample = m_sentinel_sample;
            waves = c_waves;
            trimmed_satellite_data = data;
        }
    }

    m_preview_plot->graph(0)->data().clear();
    m_preview_plot->graph(1)->data().clear();
    if (waves.size() == trimmed_satellite_data.size()) {
        m_preview_plot->graph(0)->setData(waves, trimmed_satellite_data);
    }
    if (waves.size() == sample.size()) {
        m_preview_plot->graph(1)->setData(waves, sample);
    }
    if (trimmed_satellite_data.size() != sample.size()) {
        qDebug() << "TRIMMED NOT EQUAL SAMPLE";
        return;
    }
    double result = 999;
    if (m_comboBox_calculation_method->currentText() == satc::spectral_angle) {
        result = calculateSpectralAngle(trimmed_satellite_data, sample);
    } else if (m_comboBox_calculation_method->currentText() ==
               satc::euclid_metrika) {
        result = euclideanDistance(trimmed_satellite_data, sample);
    }
    m_scene_text_item_metric_value->setPos(pos.x(), pos.y() + 5);
    m_scene_text_item_metric_value->setPlainText(QString::number(result));
    m_preview_plot->rescaleAxes(true);
    m_preview_plot->replot();

    double lat, lon;
    auto geo_coord_str =
        getGeoCoordinates(pos.x(), pos.y(), m_geo, lat, lon, true);
    ui->statusbar->showMessage(geo_coord_str);
    auto speya_data = getSentinelSpeyaValues(pos.x(), pos.y());
    auto sen2cor_ksy = getSen2CorKsy(pos.x(), pos.y());
    int class_value = 0;
    if (!m_sen2cor_data.empty()) {
        class_value =
            mask_for_sen2cor_data[(int)pos.y() * m_sen2cor_data[0].width +
                                  (int)pos.x()];
        auto class_name = getSclClassName(class_value);
        // qDebug() << "sentinel class: " << class_name;
        m_ac.showSentinelClassName(class_name);
    }
    m_ac.showAlbedoUnderCursor(speya_data, sen2cor_ksy, class_value);
    speya_data.resize(waves.size());
    m_speya_plot->graph(0)->setData(waves, speya_data);
    m_speya_plot->rescaleAxes(true);
    m_speya_plot->replot();
}

void MainWindowSatelliteComparator::samplePointOnSceneChangedEvent(
    QPointF pos) {
    m_is_bekas = false;
    m_x_image = pos.x();
    m_y_image = pos.y();
    QPointF posRounded = QPointF(m_x_image + 0.5, m_y_image + 0.5);
    m_scene_cross_square_item->setPos(posRounded);
    m_scene_cross_square_item->update();
    double lat = 0.0;
    double longitude = 0.0;

    if (m_satelite_type == sad::TIME_ROW_LANDSAT_COMBINATION ||
        m_satelite_type == sad::TIME_ROW_SENTINEL_COMBINATION) {
        getGeoCoordinates(posRounded.x(), posRounded.y(), m_time_row_geo[0],
                          lat, longitude, false);
        m_lattitude = lat;
        m_longitude = longitude;
        return;
    }
    getGeoCoordinates(posRounded.x(), posRounded.y(), m_geo, lat, longitude,
                      false);
    m_lattitude = lat;
    m_longitude = longitude;

    QVector<double> data;
    QVector<double> sample;
    QVector<double> waves;
    if (m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_9 ||
        m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_8) {
        data = getLandsat8Ksy(posRounded.x(), posRounded.y());

        if (data.empty()) return;
        if (data.size() != (int)LANDSAT_BANDS_NUMBER - 4) {
            qDebug() << "ERROR SIZE:" << data.size();
            return;
        }

        m_landsat9_sample = data;
        sample = m_landsat9_sample;
        waves = waves_landsat9;

    } else if (m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2A ||
               m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2B ||
               m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2C) {
        auto w_k = getSentinelKsy(posRounded.x(), posRounded.y());
        data = w_k.second;
        waves = w_k.first;
        m_sentinel_sample = data;
        sample = m_sentinel_sample;
    }
    auto speya_values = getSentinelSpeyaValues(posRounded.x(), posRounded.y());
    copyVectorsToClipboard(m_lattitude, m_longitude, waves,
                           sample);  // speya_values);
    m_ac.updateBasePixel(speya_values);
    m_preview_plot->graph(0)->data().clear();
    m_preview_plot->graph(1)->data().clear();
    m_preview_plot->graph(0)->setData(waves, data);
    m_preview_plot->graph(1)->setData(waves, sample);
    m_preview_plot->rescaleAxes(true);
    m_preview_plot->replot();
}

void MainWindowSatelliteComparator::openCommonLandsatHeaderData(
    const QString &satellite_name) {
    QString satellite_name_from_file;
    QString openSatMessage;
    QString headerName;
    openSatMessage =
        QString("Открыть заголовочный файл %1").arg(satellite_name);
    QFileInfo fis(satellite_name);
    if (!fis.exists()) {
        headerName = QFileDialog::getOpenFileName(
            this, openSatMessage, "", "файлы(*_MTL.json *_MTL.txt *_MTL.xml)");
    } else {
        headerName = satellite_name;
    }
    if (isDataLoaded) {
        restartApplication(headerName, 2);
        return;
    }

    ui->graphicsView_satellite_image->setIsSignal(false);
    clearLandsat9DataBands();
    clear_satellite_data();
    clear_all_layers();
    deleteTimeRowData();
    m_scene_cross_square_item->setVisible(false);
    QFile file(headerName);
    static bool isHeaderValid = false;
    if (file.exists() == false) {
        uts::showNoDataAvailable();
        return;
    }
    ProgressInformator pi(this, msg::kLoadSingleLandsatTask);
    QApplication::processEvents();
    if (m_dynamic_checkboxes_widget) m_dynamic_checkboxes_widget->clear();
    QFileInfo fi(headerName);
    m_root_path = fi.path();
    const QString extension = fi.completeSuffix();
    QList<QString> landsat_gui_available_bands;

    if (extension == "json") {
        QJsonObject jo;
        jsn::getJsonObjectFromFile(headerName, jo);
        if (jo.contains("LANDSAT_METADATA_FILE")) {
            QJsonObject image_attributes =
                jsn::getValueByPath(
                    jo, {"LANDSAT_METADATA_FILE", "IMAGE_ATTRIBUTES"})
                    .toObject();
            satellite_name_from_file =
                image_attributes.value("SPACECRAFT_ID").toString();
            title_satellite_name->setText(satellite_name_from_file);
            qDebug() << image_attributes.value("DATE_ACQUIRED").toString();
            qDebug() << image_attributes.value("SCENE_CENTER_TIME").toString();
            QJsonValue value = jsn::getValueByPath(
                jo, {"LANDSAT_METADATA_FILE", "PRODUCT_CONTENTS"});
            QJsonValue radiance_value = jsn::getValueByPath(
                jo, {"LANDSAT_METADATA_FILE",
                     "LEVEL2_SURFACE_REFLECTANCE_PARAMETERS"});
            QJsonObject check_bands = value.toObject();
            QJsonObject radiance = radiance_value.toObject();
            QJsonObject projection =
                jsn::getValueByPath(
                    jo, {"LANDSAT_METADATA_FILE", "PROJECTION_ATTRIBUTES"})
                    .toObject();
            m_geo.utmZone = projection["UTM_ZONE"].toString().toDouble();
            m_geo.ulX = projection["CORNER_UL_PROJECTION_X_PRODUCT"]
                            .toString()
                            .toDouble();
            m_geo.ulY = projection["CORNER_UL_PROJECTION_Y_PRODUCT"]
                            .toString()
                            .toDouble();
            m_geo.resX =
                projection["GRID_CELL_SIZE_REFLECTIVE"].toString().toDouble();
            m_geo.resY = -m_geo.resX;

            for (int i = 0; i < LANDSAT_BANDS_NUMBER; ++i) {
                if (check_bands.value(sad::landsat9_bands_keys[i])
                        .isUndefined()) {
                    qDebug() << "missed band: " << sad::landsat9_bands_keys[i];
                    m_landsat9_missed_channels[i] = true;
                    continue;
                }
                m_landsat9_missed_channels[i] = false;
                landsat_gui_available_bands.append(
                    sad::landsat_bands_gui_names[i]);
                auto band_file_name =
                    check_bands[sad::landsat9_bands_keys[i]].toString();
                int xS;
                int yS;
                m_landsat9_data_bands[i] =
                    readTiff(fi.path() + "/" + band_file_name, xS, yS);
                m_landsat9_bands_image_sizes[i] = {xS, yS};

                if (i < 7) {  // TODO TEST Есть только до 9 канала TEST
                              // REFLECTANCE_MULT_BAND_9  REFLECTANCE_ADD_BAND_9
                    double mult_refl =
                        radiance[sad::landsat9_mult_reflectence_keys[i]]
                            .toString()
                            .toDouble();
                    double add_refl =
                        radiance[sad::landsat9_add_reflectence_keys[i]]
                            .toString()
                            .toDouble();
                    m_reflectance_mult_add_arrays[i][0] = mult_refl;
                    m_reflectance_mult_add_arrays[i][1] = add_refl;
                }
            }
            isHeaderValid = true;
        } else {
            return;  // Пока работает только LANDSAT 9
        };
    } else if (extension == "txt") {
        auto file_names = getLandSat9BandsFromTxtFormat(
            headerName, landsat_gui_available_bands);
        satellite_name_from_file =
            getLandSatSpaceCraftIDFromTxtFormat(headerName);
        title_satellite_name->setText(satellite_name_from_file);
        read_landsat_bands_data(file_names);
        fillLandSat9ReflectanceMultAdd(headerName);
        fillLandSat9GeoData(headerName);
        isHeaderValid = true;
    } else if (extension == "xml") {
        auto data = satc::readLandsatXmlHeader(headerName);
        satellite_name_from_file = data.image_attributes.spacecraft_id;
        title_satellite_name->setText(satellite_name_from_file);
        QStringList file_names;
        for (int i = 0; i < LANDSAT_BANDS_NUMBER; ++i) {
            if (data.landsat9_missed_channels[i]) continue;
            file_names.append(data.product_contents.file_name_bands[i]);
            landsat_gui_available_bands.append(sad::landsat_bands_gui_names[i]);
            m_reflectance_mult_add_arrays[i][0] =
                data.level2_surface_reflectance_parameters
                    .reflectance_mult_band[i]
                    .toDouble();
            m_reflectance_mult_add_arrays[i][1] =
                data.level2_surface_reflectance_parameters
                    .reflectance_add_band[i]
                    .toDouble();
        }
        read_landsat_bands_data(file_names);
        m_geo.utmZone = data.projection_attributes.utm_zone.toDouble();
        m_geo.resX =
            data.projection_attributes.grid_cell_size_reflective.toDouble();
        m_geo.resY = -m_geo.resX;
        m_geo.ulX = data.projection_attributes.corner_ul_projection_x_product
                        .toDouble();
        m_geo.ulY = data.projection_attributes.corner_ul_projection_y_product
                        .toDouble();
        if (!data.isHeaderValid) return;
        isHeaderValid = true;
    }
    if (isHeaderValid == false) {
        m_satelite_type = sad::UNKNOWN_SATELLITE;
        return;
    }
    QString dataLoadingMessage =
        QString("Загрузка данных %1...").arg(satellite_name_from_file);
    ui->statusbar->showMessage(dataLoadingMessage);
    QApplication::processEvents();

    if (satellite_name_from_file == "LANDSAT_8") {
        m_satelite_type = sad::LANDSAT_8;
    } else if (satellite_name_from_file == "LANDSAT_9") {
        m_satelite_type = sad::LANDSAT_9;
    }

    // fill universal struct instead of specific (WORK IN PROGRESS)
    for (int i = 0; i < LANDSAT_BANDS_NUMBER; ++i) {
        if (m_landsat9_missed_channels
                [sad::sorted_landsat_bands_order_by_wavelength[i]])
            continue;
        qDebug() << "----check test---"
                 << sad::landsat_bands_gui_names
                        [sad::sorted_landsat_bands_order_by_wavelength[i]];
    }

    m_dynamic_checkboxes_widget = new DynamicCheckboxWidget(
        landsat_gui_available_bands, ui->verticalLayout_satellite_bands);
    m_dynamic_checkboxes_widget->setInitialCheckBoxesToggled({1, 2, 3});
    connect(m_dynamic_checkboxes_widget, SIGNAL(choosed_bands_changed()), this,
            SLOT(change_bands_and_show_image()));

    change_bands_and_show_image();
    ui->statusbar->showMessage("");
    m_is_image_created = true;
    m_scene_cross_square_item->setVisible(true);
    ui->graphicsView_satellite_image->setIsSignal(true);
    isDataLoaded = true;
}

void MainWindowSatelliteComparator::openCommonSentinelHeaderData(
    const QString &satellite_name, const QString &headerName) {
    ui->graphicsView_satellite_image->setIsSignal(false);
    if (isDataLoaded) {
        restartApplication(headerName, 0);
        return;
    }
    clearLandsat9DataBands();
    clear_satellite_data();
    clear_all_layers();
    m_scene_cross_square_item->setVisible(false);

    QFile file(headerName);
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "Не удалось открыть файл Sentinel XML";
        return;
    }

    QDomDocument doc;
    if (!doc.setContent(&file)) {
        qWarning() << "Ошибка разбора XML";
        file.close();
        return;
    }
    file.close();
    deleteTimeRowData();
    m_sentinel_metadata.solar_irradiance =
        satc::extractSolarIrradianceForSentinel(headerName);
    QFileInfo fi(headerName);
    m_root_path = fi.path();
    m_sentinel_metadata.root_path = fi.path();
    m_sentinel_metadata.product_uri =
        satc::extractSentinelProductUri(headerName);
    qDebug() << "Product uri: " << m_sentinel_metadata.product_uri;
    QString dataLoadingMessage =
        QString("Загрузка данных %1...").arg(satellite_name);
    ProgressInformator pi(this, msg::kLoadSingleSentinelTask);
    ui->statusbar->showMessage(dataLoadingMessage);
    QApplication::processEvents();

    QStringList imageFiles;
    QDomNodeList imageNodes = doc.elementsByTagName("IMAGE_FILE");
    for (int i = 0; i < imageNodes.count(); ++i) {
        QDomNode node = imageNodes.at(i);
        imageFiles << node.toElement().text();
    }
    QStringList filteredFiles;

    for (const QString &file : qAsConst(imageFiles)) {
        for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
            // Ищем точное вхождение ключа как часть имени файла
            if (file.contains("_" + sad::sentinel_bands_keys[i] + "_")) {
                filteredFiles << file;
                break;  // нашли — переходим к следующему файлу
            }
        }
    }
    // qDebug() << "check files: " << filteredFiles;
    QStringList finalFiles;
    QMap<QString, QString> bestResolutionForBand;
    const QStringList priorityOrder = {"R20m", "R10m", "R60m"};

    // Для каждого band ищем путь с наивысшим приоритетом по разрешению
    for (const QString &bandKey : sad::sentinel_bands_keys) {
        for (const QString &resolution : priorityOrder) {
            for (const QString &file : qAsConst(filteredFiles)) {
                if (file.contains(resolution) &&
                    file.contains("_" + bandKey + "_")) {
                    bestResolutionForBand[bandKey] = file;
                    break;  // нашли лучший — переходим к следующему band
                }
            }
            if (bestResolutionForBand.contains(bandKey))
                break;  // если уже найден — не ищем в меньших разрешениях
        }
    }

    // Собираем финальный список
    finalFiles = bestResolutionForBand.values();
    qDebug() << "final files: " << finalFiles;
    title_satellite_name->setText(satellite_name);

    for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
        QString target = "_" + sad::sentinel_bands_keys[i] + "_";
        QStringList list = finalFiles.filter(target);
        if (list.size() == 1) {
            m_sentinel_metadata.sentinel_missed_channels[i] = false;
            m_sentinel_metadata.files[i] = list.at(0);
        } else if (list.size() > 1) {
            qDebug() << "DUBLICATED FILES IN FINAL FILES LIST...";
        }
        target = "";
    }

    if (m_dynamic_checkboxes_widget) m_dynamic_checkboxes_widget->clear();
    QList<QString> availableBandNames;
    QString gui_channels[SENTINEL_BANDS_NUMBER];
    double central_waves[SENTINEL_BANDS_NUMBER];
    if (m_satelite_type == sad::SENTINEL_2A) {
        copyQStringArray(sad::sentinel_2A_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2A_central_wave_lengths,
                  sad::sentinel_2A_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    } else if (m_satelite_type == sad::SENTINEL_2B) {
        copyQStringArray(sad::sentinel_2B_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2B_central_wave_lengths,
                  sad::sentinel_2B_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    } else if (m_satelite_type == sad::SENTINEL_2C) {
        copyQStringArray(sad::sentinel_2C_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2C_central_wave_lengths,
                  sad::sentinel_2C_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    }

    for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
        if (!m_sentinel_metadata.sentinel_missed_channels[i]) {
            sad::BAND_DATA data;
            // if (gui_channels[i].contains("WV")) continue;
            availableBandNames << gui_channels[i];
            data.gui_name = gui_channels[i];
            data.solar_irradiance = m_sentinel_metadata.solar_irradiance[i];
            data.central_wave_length = central_waves[i];
            data.file_name = m_sentinel_metadata.files[i];

            bool isResolutionMissed = true;
            for (const QString &resolution : priorityOrder) {
                if (data.file_name.contains(resolution)) {
                    data.resolution_in_pixel_meters = resolution;
                    data.width =
                        sad::sentinel_resolutions.value(resolution).first;
                    data.height =
                        sad::sentinel_resolutions.value(resolution).second;
                    isResolutionMissed = false;
                    qDebug() << "r, w, h: " << data.resolution_in_pixel_meters
                             << data.width << data.height;
                    break;
                };
            }
            if (isResolutionMissed) {
                // TODO EXCEPTION
                // Мы обязательно должны знать разрешение
                //  Выбросить исключение
                qDebug() << "<--------------------- NO RESOLUTION EXCEPTION "
                            "!!!------------------>";
            }
            m_sentinel_data.append(data);
        }
    }
    m_dynamic_checkboxes_widget = new DynamicCheckboxWidget(
        availableBandNames, ui->verticalLayout_satellite_bands);
    m_dynamic_checkboxes_widget->setInitialCheckBoxesToggled({1, 2, 3});

    connect(m_dynamic_checkboxes_widget, SIGNAL(choosed_bands_changed()), this,
            SLOT(change_bands()));

    read_sentinel2_bands_data(m_sentinel_data, m_root_path);
    change_bands_and_show_image(m_sentinel_data);

    ui->statusbar->showMessage("");
    m_is_image_created = true;
    m_scene_cross_square_item->setVisible(true);

    QHash<QString, sad::geoTransform> sentinel_geo;
    if (finalFiles.empty() == false) {
        QFileInfo finfo(m_root_path + "/" + finalFiles[0] + ".jp2");
        QDir dir(finfo.absolutePath());
        dir.cdUp();
        dir.cdUp();
        const QString geo_file = dir.path() + "/MTD_TL.xml";
        fi.setFile(geo_file);
        auto xml_doc = fi.absoluteFilePath();
        qDebug() << xml_doc << "--->" << fi.exists();
        m_geo.utmZone = extractUTMZoneFromXML(xml_doc, m_geo);
        sentinel_geo = extractGeoPositions(xml_doc);
        m_geo.ulX = sentinel_geo["20"].ulX;
        m_geo.ulY = sentinel_geo["20"].ulY;
        m_geo.resX = 20;
        m_geo.resY = -20;

        QString date_time =
            getDateTimeFromXML(xml_doc).toString("yyyy/MM/dd hh:mm:ss");

        m_sentinel_metadata.image_attributes.date_acquired = date_time;
        m_label_date_time->setText(date_time);
        // TODO CHECK AND WARN USER ABOUT WRONG VALUES AND ERRORS
        double sunZenitAngle = satc::getSunZenitAngleForSentinel(xml_doc);
        double sunAzimutAngle = satc::getSunAzimuthAngleForSentinel(xml_doc);
        m_sentinel_metadata.sunZenithAngle = sunZenitAngle;
        m_sentinel_metadata.sunAzimuthAngle = sunAzimutAngle;
        m_sentinel_metadata.cosSunZenithAngle =
            cos(M_PI / 180.0 * sunZenitAngle);
        qDebug() << "sza" << sunZenitAngle << "saa" << sunAzimutAngle
                 << "cosSun" << m_sentinel_metadata.cosSunZenithAngle;
    }
    auto dt = QDateTime::fromString(
        m_sentinel_metadata.image_attributes.date_acquired,
        "yyyy/MM/dd hh:mm:ss");
    if (isOffsetRequired(dt)) {
        SENTINEL_BASELINE_OFFSET = -1000;
    } else {
        SENTINEL_BASELINE_OFFSET = 0;
    }
    ui->graphicsView_satellite_image->setIsSignal(true);
    auto x = m_sentinel_data[0].width / 2;
    auto y = m_sentinel_data[0].height / 2;
    samplePointOnSceneChangedEvent(QPointF(x, y));
    centerSceneOnCrossSquare();
    isDataLoaded = true;
    auto shapes = loadShapeFile("shape_files/" +
                                m_sentinel_metadata.product_uri + ".shp");
    for (int i = 0; i < shapes.size(); ++i) {
        // qDebug() << shapes[i].name;
        emit setROIpolygonsFromRouteWithName(shapes[i].pixels, shapes[i].name);
    }
}

void MainWindowSatelliteComparator::processBekasDataForComparing(
    const QVector<double> &x, const QVector<double> &y) {
    // qDebug()<<"sat_comparator: "<<x.size()<<y.size();
    if (m_satelite_type == sad::UNKNOWN_SATELLITE) return;

    if (m_satelite_type == sad::LANDSAT_9) {
        m_sat_comparator->set_satellite_responses("landsat9");
        m_sat_comparator->initial_fill_data_to_show(x, y, waves_landsat9,
                                                    m_landsat9_sample);
    } else if (m_satelite_type == sad::LANDSAT_8) {
        m_sat_comparator->set_satellite_responses("landsat9");
        m_sat_comparator->initial_fill_data_to_show(x, y, waves_landsat9,
                                                    m_landsat9_sample);
    } else if (m_satelite_type == sad::SENTINEL_2A) {
        if (!m_sat_comparator->set_satellite_responses("sentinel2A")) {
            uts::showNoSatResponsesSetted();
            return;
        };
        m_sat_comparator->initial_fill_data_to_show(x, y, waves_sentinel_2a,
                                                    m_sentinel_sample);
        qDebug() << "waves_sentinel_2a: " << waves_sentinel_2a;
        qDebug() << "sentinel_sample: " << m_sentinel_sample;
    } else if (m_satelite_type == sad::SENTINEL_2B) {
        if (!m_sat_comparator->set_satellite_responses("sentinel2B")) {
            uts::showNoSatResponsesSetted();
            return;
        };
        m_sat_comparator->initial_fill_data_to_show(x, y, waves_sentinel_2b,
                                                    m_sentinel_sample);
        qDebug() << "waves_sentinel_2b: " << waves_sentinel_2b;
        qDebug() << "sentinel_sample: " << m_sentinel_sample;
    } else if (m_satelite_type == sad::SENTINEL_2C) {
        if (!m_sat_comparator->set_satellite_responses("sentinel2C")) {
            uts::showNoSatResponsesSetted();
            return;
        }
        m_sat_comparator->initial_fill_data_to_show(x, y, waves_sentinel_2c,
                                                    m_sentinel_sample);
        qDebug() << "waves_sentinel_2c: " << waves_sentinel_2c;
        qDebug() << "sentinel_sample: " << m_sentinel_sample;
    }
    auto folded_device_spectr =
        m_sat_comparator->fold_spectr_to_satellite_responses();
    qDebug() << "folded_device_spectr: " << folded_device_spectr.size();
    if (folded_device_spectr.empty()) {
        m_is_bekas = false;
        uts::showFoldingResultError();
        return;
    }
    m_bekas_sample = folded_device_spectr;
    m_is_bekas = true;
}

void MainWindowSatelliteComparator::handleJsonRpcResult(
    const QJsonValue &result) {
    qDebug() << "call handleJsonRpcResult from MainWindowSatelliteComparator";
    qDebug() << "result:" << result.toString();
}

void MainWindowSatelliteComparator::processTestMatlabRequest(
    const QVariantMap &params) {
    QString path = params["path"].toString();
    int mode = params["mode"].toInt();
    qDebug() << "matlab вызывал Test и передал параметры: " << path << " "
             << mode;
}

void MainWindowSatelliteComparator::processpClassifiedBecasSpectraMatlabRequest(
    const QVariantMap &params) {
    QString pathMatfile = params["matFilePath"].toString();
    MatFilesOperator reader;
    BecasDataFromMatlab dataReaded =
        reader.readBecasDataFromMatlab(pathMatfile);
    if (dataReaded.isSomeErrors) {
        qDebug() << "при чтении файла произошли ошибки";
        return;
    }

    bekas_window->updateListWithClustNums(dataReaded.specNames,
                                          dataReaded.selectedClustIndxs,
                                          dataReaded.colorsOfEachSpectr);
}

void MainWindowSatelliteComparator::processpClassifiedMultiSpecMatlabRequest(
    const QVariantMap &params) {
    qDebug() << "зашли в processpClassifiedMultiSpecMatlabRequest";
    QString pathMatfile = params["matFilePath"].toString();
    MatFilesOperator reader;
    MultiSpecDataFromMatlab dataReaded =
        reader.readMultiSpecDataFromMatlab(pathMatfile);
    if (dataReaded.isSomeErrors) {
        qDebug() << "при чтении файла произошли ошибки";
        return;
    }
    paintMultiSpecPoints(dataReaded.pixelX, dataReaded.pixelY,
                         dataReaded.colorsOfEachSpectr,
                         dataReaded.selectedClustIndxs);
}

void MainWindowSatelliteComparator::updateImage() {
    if (m_image_item) {
        double coef_saturation =
            ui->widget_image_saturation_light_corrector->getCoefSaturation();
        double coef_light =
            ui->widget_image_saturation_light_corrector->getCoefLight();
        QImage imgNew =
            createModifiedImage(m_satellite_image, coef_saturation, coef_light);
        auto pixmap = QPixmap::fromImage(imgNew);
        m_scene->removeItem(m_image_item);
        delete m_image_item;
        m_image_item = new QGraphicsPixmapItem(pixmap);
        m_image_item->setZValue(0);
        m_image_item->setCursor(Qt::CrossCursor);
        m_scene->addItem(m_image_item);
        m_scene->update();
    }
}

void MainWindowSatelliteComparator::runChangeDetectionMethod(
    const QString &polygonId) {
    QString openSatMessage =
        QString("Открыть заголовочный файл %1").arg("Sentinel");
    QString headerName = getPathToSentinelHeader(this, openSatMessage);

    // DUBLICATED CODE CHANGE DETECTION FROM COMMON SENTINEL

    QFile file(headerName);
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "Не удалось открыть файл Sentinel XML";
        return;
    }
    QDomDocument doc;
    if (!doc.setContent(&file)) {
        qWarning() << "Ошибка разбора XML";
        file.close();
        return;
    }
    file.close();
    int wCloudM, hCloudM;
    ProgressInformator pi(this, msg::kChangeDetectionMetodProcessing);
    dataCloudMask =
        loadMaskForSentinel(wCloudM, hCloudM, m_sentinel_metadata.root_path);

    QFileInfo fi(headerName);
    m_root_path = fi.path();
    int wCloudM2, hCloudM2;
    dataCloudMask2 = loadMaskForSentinel(wCloudM2, hCloudM2, fi.path());

    QStringList imageFiles;
    QDomNodeList imageNodes = doc.elementsByTagName("IMAGE_FILE");
    for (int i = 0; i < imageNodes.count(); ++i) {
        QDomNode node = imageNodes.at(i);
        imageFiles << node.toElement().text();
    }
    QStringList filteredFiles;

    for (const QString &file : qAsConst(imageFiles)) {
        for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
            // Ищем точное вхождение ключа как часть имени файла
            if (file.contains("_" + sad::sentinel_bands_keys[i] + "_")) {
                filteredFiles << file;
                break;  // нашли — переходим к следующему файлу
            }
        }
    }
    QStringList finalFiles;
    QMap<QString, QString> bestResolutionForBand;
    const QStringList priorityOrder = {"R20m", "R10m", "R60m"};

    for (const QString &bandKey : sad::sentinel_bands_keys) {
        for (const QString &resolution : priorityOrder) {
            for (const QString &file : qAsConst(filteredFiles)) {
                if (file.contains(resolution) &&
                    file.contains("_" + bandKey + "_")) {
                    bestResolutionForBand[bandKey] = file;
                    break;
                }
            }
            if (bestResolutionForBand.contains(bandKey)) break;
        }
    }

    finalFiles = bestResolutionForBand.values();

    sad::SENTINEL_METADATA temp_metadata;
    QFutureWatcher<QPixmap> *change_detection_future =
        new QFutureWatcher<QPixmap>();
    QVector<sad::BAND_DATA> change_detection_data;
    sad::geoTransform change_detection_geo;

    for (const QString &file : qAsConst(finalFiles)) {
        for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
            if (file.contains("_" + sad::sentinel_bands_keys[i] + "_")) {
                temp_metadata.sentinel_missed_channels[i] = false;
                temp_metadata.files[i] = file;
                qDebug() << i << "----CD------->" << file;
                break;
            }
        }
    }

    QList<QString> availableBandNames;
    QString gui_channels[SENTINEL_BANDS_NUMBER];
    double central_waves[SENTINEL_BANDS_NUMBER];
    if (m_satelite_type == sad::SENTINEL_2A) {
        copyQStringArray(sad::sentinel_2A_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2A_central_wave_lengths,
                  sad::sentinel_2A_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    } else if (m_satelite_type == sad::SENTINEL_2B) {
        copyQStringArray(sad::sentinel_2B_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2B_central_wave_lengths,
                  sad::sentinel_2B_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    }

    for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
        if (!temp_metadata.sentinel_missed_channels[i] &&
            (i == sam::_NIR2 || i == sam::_SWIR2 || i == sam::_SWIR3)) {
            availableBandNames << gui_channels[i];
            sad::BAND_DATA data;
            data.gui_name = gui_channels[i];
            data.central_wave_length = central_waves[i];
            data.file_name = temp_metadata.files[i];

            bool isResolutionMissed = true;
            for (const QString &resolution : priorityOrder) {
                if (data.file_name.contains(resolution)) {
                    data.resolution_in_pixel_meters = resolution;
                    data.width =
                        sad::sentinel_resolutions.value(resolution).first;
                    data.height =
                        sad::sentinel_resolutions.value(resolution).second;
                    isResolutionMissed = false;
                    qDebug() << "r, w, h: " << data.resolution_in_pixel_meters
                             << data.width << data.height;
                    break;
                };
            }
            if (isResolutionMissed) {
                // TODO EXCEPTION
                // Мы обязательно должны знать разрешение
                //  Выбросить исключение
                qDebug() << "<--------------------- NO RESOLUTION EXCEPTION "
                            "!!!------------------>";
            }
            change_detection_data.append(data);
        } else {
            temp_metadata.sentinel_missed_channels[i] = false;
        }
    }
    int cd_size = change_detection_data.size();
    qDebug() << "change detection size: " << cd_size;
    if (cd_size == 3) {
        qDebug() << change_detection_data[0].gui_name
                 << change_detection_data[0].file_name;
        qDebug() << change_detection_data[1].gui_name
                 << change_detection_data[1].file_name;
        qDebug() << change_detection_data[2].gui_name
                 << change_detection_data[2].file_name;
        read_sentinel2_bands_data(change_detection_data, m_root_path);
    } else {
        return;
    }
    QString date_time_str;
    QHash<QString, sad::geoTransform> sentinel_geo;
    if (finalFiles.empty() == false) {
        QFileInfo finfo(m_root_path + "/" + finalFiles[0] + ".jp2");
        QDir dir(finfo.absolutePath());
        dir.cdUp();
        dir.cdUp();
        const QString geo_file = dir.path() + "/MTD_TL.xml";
        fi.setFile(geo_file);
        auto xml_doc = fi.absoluteFilePath();
        change_detection_geo.utmZone =
            extractUTMZoneFromXML(xml_doc, change_detection_geo);
        date_time_str =
            getDateTimeFromXML(xml_doc).toString("yyyy/MM/dd hh:mm:s");
        sentinel_geo = extractGeoPositions(xml_doc);
        change_detection_geo.ulX = sentinel_geo["20"].ulX;
        change_detection_geo.ulY = sentinel_geo["20"].ulY;
        change_detection_geo.resX = 20;
        change_detection_geo.resY = -20;
    }
    qDebug() << "cd height" << change_detection_data[0].height;
    qDebug() << "cd width" << change_detection_data[0].width;

    // DUBLICATED CODE CHANGE DETECTION FROM COMMON SENTINEL

    qDebug() << "NIR2" << m_sentinel_data[8].gui_name;
    qDebug() << "SWIR2" << m_sentinel_data[9].gui_name;
    qDebug() << "SWIR3" << m_sentinel_data[10].gui_name;

    connect(change_detection_future, &QFutureWatcher<QPixmap>::finished, [=]() {
        auto pixMap = change_detection_future->result();
        auto polItem =
            ui->graphicsView_satellite_image->getPolygonById(polygonId);
        auto br = polItem->boundingRect();
        auto new_image_item = new QGraphicsPixmapItem(pixMap);
        new_image_item->setZValue(
            ui->graphicsView_satellite_image->getMaxZValue(m_scene));

        QPointF scenePos = polItem->mapToScene(br.topLeft());

        new_image_item->setPos(scenePos);
        m_scene->addItem(new_image_item);
        ui->graphicsView_satellite_image->centerOn(new_image_item);

        auto stamp =
            QDateTime::currentDateTime().toString("yyyy-MM-dd/hh:mm:ss");
        stamp += "change_detection";
        m_layers_search_result_items.insert(stamp, new_image_item);
        m_layer_gui_list->addItemToList(stamp, "", QColor());
        GeoTiffClassLegend searchLegend;
        searchLegend.append({QColor(), ""});
        m_layer_legends.insert(stamp, searchLegend);

        change_detection_future->deleteLater();
    });

    auto polItem = ui->graphicsView_satellite_image->getPolygonById(polygonId);
    auto br = polItem->boundingRect();
    qDebug() << "bounding TL x -- y: " << br.x() << br.y();
    qDebug() << "bounding width -- height: " << br.width() << br.height();

    change_detection_future->setFuture(QtConcurrent::run([=]() -> QPixmap {
        int nYSize = br.height();
        int nXSize = br.width();
        uchar *data = new uchar[nYSize * nXSize * 3]();

        const int xOffset = br.x();  // 2200
        const int yOffset = br.y();  // 3500
        int cd_width = change_detection_data[0].width;
        int cd_height = change_detection_data[0].height;

        // Сетка 5x5 для высокой точности (25 точек вместо 4)
        const int grid_size = 5;
        double lat_grid[grid_size][grid_size];
        double lon_grid[grid_size][grid_size];

        // Вычисление координат сетки
        for (int gy = 0; gy < grid_size; ++gy) {
            for (int gx = 0; gx < grid_size; ++gx) {
                int xValue = xOffset + (gx * nXSize) / (grid_size - 1);
                int yValue = yOffset + (gy * nYSize) / (grid_size - 1);
                getGeoCoordinates(xValue, yValue, m_geo, lat_grid[gy][gx],
                                  lon_grid[gy][gx], false);
            }
        }

        //#pragma omp parallel for num_threads( \
        //std::min(8, (int)std::thread::hardware_concurrency()))
        for (int y = 0; y < nYSize; ++y) {
            int row_offset = y * nXSize * 3;

            // Определение ячейки сетки для строки y
            int gy = (y * (grid_size - 1)) / nYSize;
            double t = (double)y / nYSize * (grid_size - 1) - gy;

            for (int x = 0; x < nXSize; ++x) {
                // Определение ячейки сетки для столбца x
                int gx = (x * (grid_size - 1)) / nXSize;
                double s = (double)x / nXSize * (grid_size - 1) - gx;

                // Билинейная интерполяция в ячейке сетки
                double lat0 =
                    lat_grid[gy][gx] * (1 - s) + lat_grid[gy][gx + 1] * s;
                double lat1 = lat_grid[gy + 1][gx] * (1 - s) +
                              lat_grid[gy + 1][gx + 1] * s;
                double lon0 =
                    lon_grid[gy][gx] * (1 - s) + lon_grid[gy][gx + 1] * s;
                double lon1 = lon_grid[gy + 1][gx] * (1 - s) +
                              lon_grid[gy + 1][gx + 1] * s;

                double lat = lat0 * (1 - t) + lat1 * t;
                double lon = lon0 * (1 - t) + lon1 * t;

                QPointF point = geoToPixel(lat, lon, change_detection_geo);
                int cdX = qBound(0, static_cast<int>(point.x()), cd_width - 1);
                int cdY = qBound(0, static_cast<int>(point.y()), cd_height - 1);
                float valueCloudMask2 = 0;
                double nir2 = 0, swir3 = 0;
                if (cdX >= 0 && cdX < cd_width && cdY >= 0 && cdY < cd_height) {
                    nir2 = change_detection_data[0].data[cdY * cd_width + cdX] -
                           1000;
                    swir3 =
                        change_detection_data[2].data[cdY * cd_width + cdX] -
                        1000;
                    valueCloudMask2 = dataCloudMask2[cdY * cd_width + cdX];
                }

                float valueCloudMask =
                    dataCloudMask[((y + yOffset) * wCloudM) + x + xOffset];

                if (valueCloudMask < 10 && valueCloudMask2 < 10) {
                    double nbr = sam::calculateNBR(nir2, swir3);

                    auto values = getKsyValues(x + xOffset, y + yOffset);
                    auto waves = getWaves();
                    auto bv = getBandsValues(waves, values, m_satelite_type);
                    double nbr_loaded = sam::calculateNBR(bv.nir2, bv.swir3);

                    nbr = nbr_loaded - nbr;

                    uchar nbr_8bit = qBound(
                        uchar(0), static_cast<uchar>((nbr + 1.0) * 127.5),
                        uchar(255));

                    int pixel_offset = row_offset + x * 3;
                    data[pixel_offset] = data[pixel_offset + 1] =
                        data[pixel_offset + 2] = nbr_8bit;
                } else {
                    int pixel_offset = row_offset + x * 3;
                    data[pixel_offset] = 0;
                    data[pixel_offset + 1] = 0;
                    data[pixel_offset + 2] = 255;
                }
            }
        }

        QImage img(data, nXSize, nYSize, nXSize * 3, QImage::Format_RGB888);
        // img.save("last_change_detection.png", "PNG");
        // QImage imgCopy = img;
        // applyContrast(imgCopy, 0.6);
        // imgCopy.save(QApplication::applicationDirPath() +
        // "/cd_contrasted.png"); openImageByDesktop("cd_contrasted.png");
        QPixmap pixmap = QPixmap::fromImage(img);
        delete[] data;
        delete[] dataCloudMask;
        delete[] dataCloudMask2;
        for (int i = 0; i < change_detection_data.size(); ++i) {
            if (change_detection_data[i].data)
                delete[] change_detection_data[i].data;
        }

        return pixmap;
    }));
}

QStringList MainWindowSatelliteComparator::getLandSat9BandsFromTxtFormat(
    const QString &path, QList<QString> &available_gui_bands) {
    QStringList bands;
    QFile file(path);
    if (file.exists() == false) return bands;
    QTextStream ts(&file);
    ts.setCodec("UTF-8");
    if (file.open(QIODevice::ReadOnly) == false) return bands;
    QString temp;
    QStringList bands_lines;
    bool isGroupProductContentsStart = false;
    while (ts.readLineInto(&temp)) {
        if (temp.contains("GROUP = PRODUCT_CONTENTS")) {
            isGroupProductContentsStart = true;
        }
        if (temp.contains("END_GROUP = PRODUCT_CONTENTS")) {
            break;
        }
        if (isGroupProductContentsStart == false) continue;
        if (temp.contains("FILE_NAME_BAND_")) {
            bands_lines.append(temp);
            temp = temp.mid(temp.indexOf('"'), temp.lastIndexOf('"'));
            temp.replace('"', "");
            bands.append(temp);
        }
    }
    // qDebug()<<bands_lines;
    for (int i = 0; i < LANDSAT_BANDS_NUMBER; ++i) {
        QString searchString = sad::landsat9_bands_keys[i];
        bool found = false;
        for (const QString &item : bands_lines) {
            if (item.contains(searchString, Qt::CaseSensitive)) {
                found = true;
                // qDebug()<<item<<"********** MATCHED
                // ****************"<<searchString;
                break;
            }
        }
        if (found == false) {
            qDebug() << "missed band: " << sad::landsat9_bands_keys[i];
            m_landsat9_missed_channels[i] = true;
        } else {
            m_landsat9_missed_channels[i] = false;
            available_gui_bands.append(sad::landsat_bands_gui_names[i]);
        }
    }
    return bands;
}

QString MainWindowSatelliteComparator::getLandSatSpaceCraftIDFromTxtFormat(
    const QString &path) {
    QFile file(path);
    if (file.exists() == false) return "";
    QTextStream ts(&file);
    ts.setCodec("UTF-8");
    if (file.open(QIODevice::ReadOnly) == false) return "";
    QString temp;
    QStringList bands_lines;
    bool isGroupImageAttributes = false;
    while (ts.readLineInto(&temp)) {
        if (temp.contains("GROUP = IMAGE_ATTRIBUTES")) {
            isGroupImageAttributes = true;
        }
        if (temp.contains("END_GROUP = IMAGE_ATTRIBUTES")) {
            break;
        }
        if (isGroupImageAttributes == false) continue;
        if (temp.contains("SPACECRAFT_ID")) {
            bands_lines.append(temp);
            temp = temp.mid(temp.indexOf('"'), temp.lastIndexOf('"'));
            temp.replace('"', "");
            return temp;
        }
    }
    return "";
}

void MainWindowSatelliteComparator::fillLandSat9ReflectanceMultAdd(
    const QString &path) {
    QFile file(path);
    if (file.exists() == false) return;
    QTextStream ts(&file);
    ts.setCodec("UTF-8");
    if (file.open(QIODevice::ReadOnly) == false) return;
    QString temp;
    QVector<double> mult;
    QVector<double> add;
    bool isReflectanceGroup = false;
    while (ts.readLineInto(&temp)) {
        temp = temp.trimmed();
        if (temp == "GROUP = LEVEL2_SURFACE_REFLECTANCE_PARAMETERS") {
            isReflectanceGroup = true;
            continue;
        }
        if (isReflectanceGroup == false) continue;
        if (temp == "END_GROUP = LEVEL2_SURFACE_REFLECTANCE_PARAMETERS") {
            break;
        }
        if (temp.contains("REFLECTANCE_MULT_BAND_")) {
            temp = temp.mid(temp.indexOf("= "), temp.size() - 1);
            temp.replace("= ", "");
            mult.append(temp.toDouble());
        } else if (temp.contains("REFLECTANCE_ADD_BAND_")) {
            temp = temp.mid(temp.indexOf("= "), temp.size() - 1);
            temp.replace("= ", "");
            add.append(temp.toDouble());
        }
    }

    if (mult.size() != add.size()) {
        qDebug() << "SIZES ARE NOT THE SAME....";
        return;
    }
    if (mult.size() > LANDSAT_BANDS_NUMBER) {
        qDebug() << "SIZE TOO BIG...";
        return;
    }
    for (int i = 0; i < mult.size(); ++i) {
        m_reflectance_mult_add_arrays[i][0] = mult[i];
        m_reflectance_mult_add_arrays[i][1] = add[i];
    }
}

void MainWindowSatelliteComparator::fillLandSat9GeoData(const QString &path) {
    QFile file(path);
    if (file.exists() == false) return;
    QTextStream ts(&file);
    ts.setCodec("UTF-8");
    if (file.open(QIODevice::ReadOnly) == false) return;
    QString temp;
    bool isProjectionGroup = false;
    while (ts.readLineInto(&temp)) {
        if (temp.contains("GROUP = PROJECTION_ATTRIBUTES")) {
            isProjectionGroup = true;
            continue;
        }
        if (isProjectionGroup == false) continue;
        if (temp.contains("END_GROUP = PROJECTION_ATTRIBUTES")) {
            break;
        }
        if (temp.contains("CORNER_UL_PROJECTION_X_PRODUCT")) {
            temp = temp.mid(temp.indexOf("= "), temp.size() - 1);
            temp.replace("= ", "");
            m_geo.ulX = temp.toDouble();
        } else if (temp.contains("CORNER_UL_PROJECTION_Y_PRODUCT")) {
            temp = temp.mid(temp.indexOf("= "), temp.size() - 1);
            temp.replace("= ", "");
            m_geo.ulY = temp.toDouble();
        } else if (temp.contains("UTM_ZONE")) {
            temp = temp.mid(temp.indexOf("= "), temp.size() - 1);
            temp.replace("= ", "");
            m_geo.utmZone = temp.toDouble();
        } else if (temp.contains("GRID_CELL_SIZE_REFLECTIVE")) {
            temp = temp.mid(temp.indexOf("= "), temp.size() - 1);
            temp.replace("= ", "");
            m_geo.resX = temp.toDouble();
            m_geo.resY = -m_geo.resX;
        }
    }
}

void MainWindowSatelliteComparator::clearLandsat9DataBands() {
    for (int i = 0; i < LANDSAT_BANDS_NUMBER; ++i) {
        if (m_landsat9_missed_channels[i]) continue;
        if (m_landsat9_data_bands[i] == nullptr) continue;
        delete[] m_landsat9_data_bands[i];
        m_landsat9_missed_channels[i] = true;
        m_landsat9_data_bands[i] = nullptr;
    }
}

void MainWindowSatelliteComparator::cursorPointOnSceneChangedEventTimeRow(
    const QPointF &pos, const bool is_landsat) {
    if (m_time_row.empty()) return;
    int xSize = INT_MAX;
    int ySize = INT_MAX;
    for (int i = 0; i < m_time_row.size(); ++i) {
        if (xSize > m_time_row[i][0].width) xSize = m_time_row[i][0].width;
        if (ySize > m_time_row[i][0].height) ySize = m_time_row[i][0].height;
    }

    if (pos.x() >= xSize || pos.x() < 0) return;
    if (pos.y() >= ySize || pos.y() < 0) return;

    const QString x_y = "x: %1   y:%2";
    QString x_y_message =
        x_y.arg(QString::number(pos.x()), QString::number(pos.y()));
    m_label_scene_coord->setText(x_y_message);
    double latitude = 0.0;
    double longitude = 0.0;
    auto geo_coord_str = getGeoCoordinates(pos.x(), pos.y(), m_time_row_geo[0],
                                           latitude, longitude, true);
    ui->statusbar->showMessage(geo_coord_str);
    QVector<QPointF> m_points(m_time_row.size());
    for (int i = 0; i < m_time_row.size(); ++i) {
        m_points[i] = (geoToPixel(latitude, longitude, m_time_row_geo[i]));
        if (m_points[i].x() >= xSize || m_points[i].x() < 0) return;
        if (m_points[i].y() >= ySize || m_points[i].y() < 0) return;
    }
    QVector<double> waves_vi_indexes;
    QVector<double> values_vi_indexes;
    QVector<sad::BANDS_FOR_CALCULATING_INDEXES> data_indexes;
    for (int i = 0; i < m_points.size(); ++i) {
        m_viewers[i]->centerOnPoint(m_points[i]);
        uint16_t value = 0;
        QVector<double> one_ksy;
        QVector<double> waves;
        int red_band_index = 0;
        int nir_band_index = 0;
        int swir1_index = 0;

        if (is_landsat) {
            red_band_index = 3;
            nir_band_index = 4;
            swir1_index = 5;
        } else {
            red_band_index = 3;
            nir_band_index = 7;  // B8
            swir1_index = 9;     // B11
        }

        sad::BANDS_FOR_CALCULATING_INDEXES values;
        for (int j = 0; j < m_time_row[i].size(); ++j) {
            value = m_time_row[i][j]
                        .data[((int)m_points[i].y() * m_time_row[i][j].width) +
                              (int)m_points[i].x()];
            double one_ksy_value;
            if (is_landsat) {
                one_ksy_value = m_time_row[i][j].reflectance_mult * value +
                                m_time_row[i][j].reflectance_add;
            } else {
                int SENTINEL_OFFSET =
                    m_time_row_sentinel_metadatas[i].BASE_LINE_OFFSET;
                one_ksy_value = (value + SENTINEL_OFFSET) / 10000.0;
            }

            if (one_ksy_value == 0 || one_ksy_value > 1) continue;
            if (j == red_band_index) {
                values.RED_BAND = one_ksy_value;
            }  // red value    3 sentinel
            if (j == nir_band_index) {
                values.NIR_BAND = one_ksy_value;
            }  // nir value    6 sentinel
            if (j == swir1_index) {
                values.SWIR1_BAND = one_ksy_value;
            }  // swir1 value  9 sentinel
            one_ksy.push_back(one_ksy_value);
            waves.push_back(m_time_row[i][j].central_wave_length);
        }
        data_indexes.push_back(values);
        m_preview_plot->graph(i)->data().clear();
        m_preview_plot->graph(i)->setData(waves, one_ksy);
        m_preview_plot->rescaleAxes(true);
        m_preview_plot->replot();
        if (i == 0) {
            waves_vi_indexes = waves;
            values_vi_indexes = one_ksy;
        }
    }

    QVector<double> ndvi_time_row;
    QVector<double> ndmi_time_row;
    for (int i = 0; i < data_indexes.size(); ++i) {
        double ndvi = sam::calculateNDVI(data_indexes[i].NIR_BAND,
                                         data_indexes[i].RED_BAND);
        double ndmi = sam::calculateNDMI(data_indexes[i].NIR_BAND,
                                         data_indexes[i].SWIR1_BAND);
        ndvi_time_row.push_back(ndvi);
        ndmi_time_row.push_back(ndmi);
    }
    showTimeRowIndexesDataViaPlot(std::move(ndvi_time_row),
                                  std::move(ndmi_time_row));

    /* auto ndvi_ndmi_indexes = getIndexesForTimeRow(m_points);
    auto ndvi_vector = ndvi_ndmi_indexes.ndvi_time_row;
    qDebug()<<"----------------------------------";
    for(const auto &value: ndvi_vector){
        qDebug()<<"ndvi: "<<value;
    }
    qDebug()<<"----------------------------------";*/
    // qDebug()<<"ndvi -->"<<ndvi_ndmi_indexes.ndvi_time_row.size();
    // qDebug()<<"ndmi -->"<<ndvi_ndmi_indexes.ndvi_time_row.size();
    if (!is_landsat) {
        auto sat_type = sad::SATELLITE_TYPE::SENTINEL_2A;
        auto bv = getBandsValues(waves_vi_indexes, values_vi_indexes, sat_type);

        double dswi = sam::calculateDSWI(bv.nir1, bv.green, bv.swir2, bv.red);
        double evi = sam::calculateEVI(bv.nir1, bv.red, bv.blue);
        double ndvi = sam::calculateNDVI(bv.nir1, bv.red);
        double ndmi = sam::calculateNDMI(bv.nir1, bv.swir2);

        m_spectralWidget->setIndices({{sam::kSpectralIndexNDVI, ndvi},
                                      {{sam::kSpectralIndexNDMI}, {ndmi}},
                                      {{sam::kSpectralIndexDSWI}, {dswi}},
                                      {sam::kSpectralIndexEVI, evi}});
    }
}

uint16_t *MainWindowSatelliteComparator::readTiff(const QString &path,
                                                  int &xSize, int &ySize) {
    QString imgPath = path;
    QByteArray ba = imgPath.toUtf8();
    QFile file(imgPath);
    QTextStream ts(&file);
    ts.setCodec("UTF-8");
    bool isFileExists = file.exists();

    if (false == isFileExists) {
        qDebug() << "File exists: -->" << path << isFileExists;
        return nullptr;
    }
    const char *fileName = ba.constData();

    GDALDataset *poDataset = (GDALDataset *)GDALOpen(fileName, GA_ReadOnly);
    GDALRasterBand *poBand;
    poBand = poDataset->GetRasterBand(1);
    xSize = poBand->GetXSize();
    ySize = poBand->GetYSize();
    uint16_t *raster = new uint16[xSize * ySize];
    poBand->RasterIO(GF_Read, 0, 0, xSize, ySize, raster, xSize, ySize,
                     GDT_UInt16, 0, 0);
    GDALClose(poDataset);
    return raster;
}

void MainWindowSatelliteComparator::read_landsat_bands_data(
    const QStringList &file_names) {
    for (int i = 0; i < file_names.size(); ++i) {
        auto band_file_name = file_names[i];
        int xS = 0;
        int yS = 0;
        m_landsat9_data_bands[i] =
            readTiff(m_root_path + "/" + band_file_name, xS, yS);
        // qDebug()<<"x y -- sizes: "<<xS<<yS;
        m_landsat9_bands_image_sizes[i] = {xS, yS};
    }
}

QVector<double> MainWindowSatelliteComparator::getLandsat8Speya(const int x,
                                                                const int y) {
    if (m_is_image_created == false) return {};
    int xSize = m_landsat9_bands_image_sizes->first;
    int ySize = m_landsat9_bands_image_sizes->second;
    if (x > xSize || y > ySize) return {};
    if (x < 0 || y < 0) return {};
    QVector<double> speya;
    for (int i = 0; i < LANDSAT_BANDS_NUMBER; ++i) {
        if (i == 7 || i == 9 || i == 10)
            continue;  // пропускаем каналы panchrom, и последние два LWR-100m
        uint16_t value = m_landsat9_data_bands[i][(y * xSize) + x];
        double speya_d = m_radiance_mult_add_arrays[i][0] * value +
                         m_radiance_mult_add_arrays[i][1];
        speya.append(speya_d);
    }
    // qDebug()<<"speya: --> "<<speya;
    return speya;
}

inline QVector<double> MainWindowSatelliteComparator::getLandsat8Ksy(
    const int x, const int y) {
    if (m_is_image_created == false) return {};
    int xSize = m_landsat9_bands_image_sizes->first;
    int ySize = m_landsat9_bands_image_sizes->second;
    if (x > xSize || y > ySize) return {};
    if (x < 0 || y < 0) return {};
    QVector<double> ksy;
    for (int i = 0; i < LANDSAT_BANDS_NUMBER; ++i) {
        if (i == 7 || i == 8 || i == 9 || i == 10)
            continue;  // пропускаем каналы panchrom, и последние два LWR-100m
        uint16_t value = m_landsat9_data_bands[i][(y * xSize) + x];
        double ksy_d = m_reflectance_mult_add_arrays[i][0] * value +
                       m_reflectance_mult_add_arrays[i][1];
        ksy.append(ksy_d);
    }
    return ksy;
}

void MainWindowSatelliteComparator::paintSamplePoints(const QColor &color) {
    if (m_satelite_type == sad::SATELLITE_TYPE::TIME_ROW_LANDSAT_COMBINATION) {
        return;
    }
    int xSize = 0;
    int ySize = 0;
    QVector<double> sample;

    if (m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_8 ||
        m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_9) {
        xSize = m_landsat9_bands_image_sizes->first;
        ySize = m_landsat9_bands_image_sizes->second;
        sample = m_landsat9_sample;
    } else if (m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2A ||
               m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2B ||
               m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2C) {
        if (m_sentinel_data.empty()) return;  // MESSAGE WARNING
        xSize = m_sentinel_data[0].width;
        ySize = m_sentinel_data[0].height;
        sample = m_sentinel_sample;
        if (sample.empty()) return;
    };

    int total_pixels = xSize * ySize;

    if (m_is_bekas) {
        sample = m_bekas_sample;
    }

    auto new_layer = new uchar[total_pixels * 4];

    int midY = ySize / 2;
    int offset1 = 0;
    int offset2 = midY * xSize * 4;

    std::thread t1(&MainWindowSatelliteComparator::processLayer, this,
                   new_layer, xSize, 0, midY, sample, color, offset1);
    std::thread t2(&MainWindowSatelliteComparator::processLayer, this,
                   new_layer, xSize, midY, ySize, sample, color, offset2);
    t1.join();
    t2.join();
    auto cleanup = [](void *info) { delete[] static_cast<uchar *>(info); };
    auto img = QImage(new_layer, xSize, ySize, xSize * 4,
                      QImage::Format_RGBA8888, cleanup, new_layer);
    auto pixmap = QPixmap::fromImage(img);
    auto new_image_item = new QGraphicsPixmapItem(pixmap);
    new_image_item->setZValue(
        ui->graphicsView_satellite_image->getMaxZValue(m_scene));
    m_scene->addItem(new_image_item);
    ui->graphicsView_satellite_image->centerOn(m_scene_cross_square_item);

    const QString searchParams = m_comboBox_calculation_method->currentText() +
                                 ": " +
                                 QString::number(euclid_param_spinbox->value());
    auto stamp = QDateTime::currentDateTime().toString("yyyy-MM-dd/hh:mm:ss");
    m_layers_search_result_items.insert(stamp, new_image_item);
    m_layer_gui_list->addItemToList(stamp, searchParams, color);
    GeoTiffClassLegend searchLegend;
    searchLegend.append({color, searchParams});
    m_layer_legends.insert(stamp, searchLegend);
}

void MainWindowSatelliteComparator::paintMultiSpecPoints(
    const QVector<int> &pixelX, const QVector<int> &pixelY,
    const QVector<QColor> &colors, const QVector<int> &clusterIndexes) {
    if (!m_image_item) {
        qWarning() << "paintMultiSpecPoints: base image item is null";
        return;
    }
    if (pixelX.isEmpty() || pixelY.isEmpty() || colors.isEmpty()) {
        qWarning() << "paintMultiSpecPoints: empty input data";
        return;
    }
    if (pixelX.size() != pixelY.size() || pixelX.size() != colors.size()) {
        qWarning() << "paintMultiSpecPoints: size mismatch" << pixelX.size()
                   << pixelY.size() << colors.size();
        return;
    }

    // Если MATLAB прислал selectedClustIndxs не того размера (или не прислал
    // вовсе) - просто не подписываем классы реальными номерами кластеров,
    // но саму отрисовку это не ломает.
    const bool hasClusterIndexes = (clusterIndexes.size() == pixelX.size());
    if (!clusterIndexes.isEmpty() && !hasClusterIndexes) {
        qWarning() << "paintMultiSpecPoints: clusterIndexes size mismatch, "
                      "легенда по номерам кластеров не будет построена";
    }

    const int xSize = m_satellite_image.width();
    const int ySize = m_satellite_image.height();
    if (xSize <= 0 || ySize <= 0) {
        qWarning() << "paintMultiSpecPoints: invalid image size" << xSize
                   << ySize;
        return;
    }

    auto *newlayer = new uchar[xSize * ySize * 4];
    memset(newlayer, 0, xSize * ySize * 4);

    GeoTiffClassLegend clusterLegend;
    QSet<int> seenClusters;

    for (int i = 0; i < pixelX.size(); ++i) {
        const int x = pixelX[i];
        const int y = pixelY[i];
        if (x < 0 || y < 0 || x >= xSize || y >= ySize) {
            qWarning() << "paintMultiSpecPoints: point out of bounds" << x << y;
            continue;
        }
        const QColor &color = colors[i];
        const int offset = (y * xSize + x) * 4;
        newlayer[offset + 0] = static_cast<uchar>(color.red());
        newlayer[offset + 1] = static_cast<uchar>(color.green());
        newlayer[offset + 2] = static_cast<uchar>(color.blue());
        newlayer[offset + 3] = 255;

        if (hasClusterIndexes) {
            const int clusterIdx = clusterIndexes[i];
            if (!seenClusters.contains(clusterIdx)) {
                seenClusters.insert(clusterIdx);
                clusterLegend.append(
                    {color, QString("Кластер %1").arg(clusterIdx)});
            }
        }
    }

    auto cleanup = [](void *info) { delete[] static_cast<uchar *>(info); };
    QImage img(newlayer, xSize, ySize, xSize * 4, QImage::Format_RGBA8888,
               cleanup, newlayer);
    auto pixmap = QPixmap::fromImage(img);
    auto *newimageitem = new QGraphicsPixmapItem(pixmap);
    newimageitem->setZValue(
        ui->graphicsView_satellite_image->getMaxZValue(m_scene));
    m_scene->addItem(newimageitem);

    auto stamp = QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss");
    m_layers_search_result_items.insert(stamp, newimageitem);
    m_layer_gui_list->addItemToList(stamp, "", QColor(0, 255, 0));

    if (!clusterLegend.isEmpty()) {
        m_layer_legends.insert(stamp, clusterLegend);
    }

    m_scene->update();
}

QString MainWindowSatelliteComparator::getGeoCoordinates(
    const double x, const double y, const sad::geoTransform &geo,
    double &latitude, double &longitude, bool isStringReturn) {
    // Создаем проекцию UTM
    OGRSpatialReference utmSrs;
    utmSrs.SetProjCS("UTM");
    utmSrs.SetWellKnownGeogCS("WGS84");  // DATUM из MTL.json
    utmSrs.SetUTM(geo.utmZone,
                  geo.isNorth);  // Северное - true или южное - false полушарие

    // Создаем целевую проекцию (WGS84)
    OGRSpatialReference wgs84Srs;
    wgs84Srs.SetWellKnownGeogCS("WGS84");

    // Создаем преобразователь координат
    OGRCoordinateTransformation *transformer =
        OGRCreateCoordinateTransformation(&utmSrs, &wgs84Srs);

    // Вычисляем координаты в проекции UTM
    double utmX = geo.ulX + x * geo.resX + y * 0;
    double utmY = geo.ulY + x * 0 + y * geo.resY;

    // Преобразуем UTM -> WGS84 (широта/долгота)
    double lon = utmX;
    double lat = utmY;
    if (!transformer->Transform(1, &lon, &lat)) {
        OCTDestroyCoordinateTransformation(transformer);
        return "";
    }
    OCTDestroyCoordinateTransformation(transformer);
    // m_lattitude = lat;
    // m_longitude = lon;
    latitude = lat;
    longitude = lon;

    if (isStringReturn) {
        QString lat_lon = QString("Широта: %1 Долгота: %2")
                              .arg(lat, 0, 'f', 7)
                              .arg(lon, 0, 'f', 7);

        return lat_lon;
    }

    return "";
}

QPointF MainWindowSatelliteComparator::geoToPixel(double latitude,
                                                  double longitude,
                                                  const sad::geoTransform &gt) {
    static OGRSpatialReference srcSRS;
    static OGRSpatialReference dstSRS;
    static OGRCoordinateTransformation *coordTransform = nullptr;

    if (!coordTransform) {
        srcSRS.SetWellKnownGeogCS("WGS84");
        dstSRS.SetUTM(gt.utmZone, gt.isNorth);
        dstSRS.SetWellKnownGeogCS("WGS84");
        coordTransform = OGRCreateCoordinateTransformation(&srcSRS, &dstSRS);
    }

    double x = longitude;
    double y = latitude;

    if (!coordTransform || !coordTransform->Transform(1, &x, &y)) {
        return QPointF(-1, -1);
    }

    int pixelX = static_cast<int>((x - gt.ulX) / gt.resX);
    int pixelY = static_cast<int>((y - gt.ulY) / gt.resY);
    return QPointF(pixelX, pixelY);
}

QPoint MainWindowSatelliteComparator::geoToPixelUsingRotation(
    double latitude, double longitude, const sad::geoTransform &gt) {
    // Создаем проекции локально для поддержки разных UTM-зон
    OGRSpatialReference srcSRS;
    srcSRS.SetWellKnownGeogCS("WGS84");

    OGRSpatialReference dstSRS;
    dstSRS.SetProjCS("UTM");
    dstSRS.SetWellKnownGeogCS("WGS84");
    dstSRS.SetUTM(gt.utmZone, gt.isNorth);

    // Создаем преобразователь координат WGS84 -> UTM
    OGRCoordinateTransformation *coordTransform =
        OGRCreateCoordinateTransformation(&srcSRS, &dstSRS);

    if (coordTransform == nullptr) {
        qCritical()
            << "Не удалось создать преобразователь координат WGS84 -> UTM";
        return QPoint(-1, -1);
    }

    double x = longitude;  // X — это долгота
    double y = latitude;   // Y — это широта

    // Переводим градусы в метры UTM
    if (!coordTransform->Transform(1, &x, &y)) {
        OCTDestroyCoordinateTransformation(coordTransform);
        qWarning() << "Ошибка трансформации градусов WGS84 в метры UTM";
        return QPoint(-1, -1);
    }

    // Освобождаем память трансформатора
    OCTDestroyCoordinateTransformation(coordTransform);

    // --- ВЫЧИСЛЕНИЕ ИНДЕКСОВ ПИКСЕЛЕЙ (Линейная алгебра для повернутого
    // растра) ---

    // 1. Находим детерминант матрицы аффинного преобразования
    double det = gt.resX * gt.resY - gt.rotateX * gt.rotateY;

    // Проверка на вырожденность матрицы
    if (std::abs(det) < 1e-9) {
        qCritical()
            << "Ошибка: Матрица GeoTransform вырожденная, пересчет невозможен!";
        return QPoint(-1, -1);
    }

    // 2. Находим разность между полученными UTM-координатами и левым верхним
    // углом снимка
    double dX = x - gt.ulX;
    double dY = y - gt.ulY;

    // 3. Вычисляем непрерывные (дробные) координаты пикселя по формуле Крамера
    double pixelXContinuous = (dX * gt.resY - dY * gt.rotateX) / det;
    double pixelYContinuous = (gt.resX * dY - gt.rotateY * dX) / det;

    // 4. Округляем строго вниз до ближайшего целого индекса пикселя
    int pixelX = static_cast<int>(std::floor(pixelXContinuous));
    int pixelY = static_cast<int>(std::floor(pixelYContinuous));

    return QPoint(pixelX, pixelY);
}

QString MainWindowSatelliteComparator::getGeoCoordinatesUsingRotation(
    const int x, const int y, const sad::geoTransform &geo, double &latitude,
    double &longitude, bool isStringReturn) {
    // Создаем проекцию UTM
    OGRSpatialReference utmSrs;
    utmSrs.SetProjCS("UTM");
    utmSrs.SetWellKnownGeogCS("WGS84");
    utmSrs.SetUTM(geo.utmZone, geo.isNorth);

    // Создаем целевую проекцию (WGS84)
    OGRSpatialReference wgs84Srs;
    wgs84Srs.SetWellKnownGeogCS("WGS84");

    // Задаем традиционное правило осей (X = Долгота, Y = Широта)
    // utmSrs.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    // wgs84Srs.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);

    // Создаем преобразователь координат
    OGRCoordinateTransformation *transformer =
        OGRCreateCoordinateTransformation(&utmSrs, &wgs84Srs);

    if (transformer == nullptr) {
        qCritical()
            << "Не удалось создать преобразователь координат UTM -> WGS84";
        return "";
    }

    // Смещение на 0.5 для получения координат ЦЕНТРА пикселя
    double pX = x + 0.5;
    double pY = y + 0.5;

    // ВЫЧИСЛЯЕМ КООРДИНАТЫ В ПРОЕКЦИИ UTM С УЧЕТОМ ПОВОРОТА (РОТАЦИИ)
    double utmX = geo.ulX + pX * geo.resX + pY * geo.rotateX;
    double utmY = geo.ulY + pX * geo.rotateY + pY * geo.resY;

    // Преобразуем UTM -> WGS84 (широта/долгота)
    double lon = utmX;
    double lat = utmY;

    if (!transformer->Transform(1, &lon, &lat)) {
        OCTDestroyCoordinateTransformation(transformer);
        qWarning() << "Ошибка трансформации координат для пикселя:" << x << y;
        return "";
    }

    OCTDestroyCoordinateTransformation(transformer);

    latitude = lat;
    longitude = lon;

    if (isStringReturn) {
        return QString("Широта: %1 Долгота: %2")
            .arg(lat, 0, 'f', 6)
            .arg(lon, 0, 'f', 6);
    }

    return "";
}

inline double MainWindowSatelliteComparator::euclideanDistance(
    const QVector<double> &v1, const QVector<double> &v2) noexcept {
    if (v1.size() != v2.size()) {
        return std::numeric_limits<double>::quiet_NaN();
    }

    double sum = 0.0;
    const int N = static_cast<int>(v1.size());

    // Unrolled loop для C++14 (x2 быстрее)
    for (int i = 0; i < N; ++i) {
        const double diff = v1[i] - v2[i];
        sum += diff * diff;  // FMA friendly
    }

    return sum > 0.0 ? std::sqrt(sum) : 0.0;
}

inline double MainWindowSatelliteComparator::calculateSpectralAngle(
    const QVector<double> &S1, const QVector<double> &S2) {
    if (S1.size() != S2.size()) {
        return -1;
    }

    double dotProduct = 0.0;
    double normS1 = 0.0;
    double normS2 = 0.0;

    for (int i = 0; i < S1.size(); ++i) {
        dotProduct += S1[i] * S2[i];
        normS1 += S1[i] * S1[i];
        normS2 += S2[i] * S2[i];
    }

    normS1 = qSqrt(normS1);
    normS2 = qSqrt(normS2);

    double cosineTheta = dotProduct / (normS1 * normS2);

    return qAcos(cosineTheta) * 180.0 / M_PI;  // Возвращаем угол в градусах
}

void MainWindowSatelliteComparator::showGoogleMap() {
    if (std::isnan(m_lattitude) || std::isnan(m_longitude)) {
        uts::showNoDataAvailable();
        return;
    };
    std::string command = "start ";
    command.append(maps_utility::makeGoogleUrl(m_lattitude, m_longitude));
    system(command.c_str());
}

void MainWindowSatelliteComparator::resetColorsToDefaultRGB() {
    ui->widget_image_saturation_light_corrector->setDefaultSatLightValues();
    ui->widget_image_saturation_light_corrector->setDefaultStretchValues();
    if (m_dynamic_checkboxes_widget) {
        m_dynamic_checkboxes_widget->setRGBchannels();
        if (m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_8 ||
            m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_9) {
            change_bands_and_show_image();
        } else if (m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2A ||
                   m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2B ||
                   m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2C) {
            change_bands_and_show_image(m_sentinel_data);
        }
    }
}

void MainWindowSatelliteComparator::change_bands_and_show_image() {
    auto bands = m_dynamic_checkboxes_widget->get_choosed_bands();
    int idxR = -1, idxG = -1, idxB = -1;
    for (const auto &b : bands) {
        if (b.second == RED) idxR = b.first;
        if (b.second == GREEN) idxG = b.first;
        if (b.second == BLUE) idxB = b.first;
    }
    if (idxR < 0 || idxG < 0 || idxB < 0 || idxR >= LANDSAT_BANDS_NUMBER ||
        idxG >= LANDSAT_BANDS_NUMBER || idxB >= LANDSAT_BANDS_NUMBER ||
        !m_landsat9_data_bands[idxR] || !m_landsat9_data_bands[idxG] ||
        !m_landsat9_data_bands[idxB])
        return;

    const int w = m_landsat9_bands_image_sizes[idxR].first;
    const int h = m_landsat9_bands_image_sizes[idxR].second;

    auto lowP = ui->widget_image_saturation_light_corrector->getLowPct();
    auto highP = ui->widget_image_saturation_light_corrector->getHighPct();
    auto gamma = ui->widget_image_saturation_light_corrector->getGamma();
    showRgbImage(m_landsat9_data_bands[idxR], m_landsat9_data_bands[idxG],
                 m_landsat9_data_bands[idxB], w, h, lowP, highP, gamma);
}

void MainWindowSatelliteComparator::change_bands_and_show_image(
    const QVector<sad::BAND_DATA> &band_data) {
    if (band_data.empty()) return;
    auto bands = m_dynamic_checkboxes_widget->get_choosed_bands();
    int idxR = -1, idxG = -1, idxB = -1;
    for (const auto &b : bands) {
        if (b.second == RED) idxR = b.first;
        if (b.second == GREEN) idxG = b.first;
        if (b.second == BLUE) idxB = b.first;
    }
    if (idxR < 0 || idxG < 0 || idxB < 0 || idxR >= band_data.size() ||
        idxG >= band_data.size() || idxB >= band_data.size())
        return;

    auto lowP = ui->widget_image_saturation_light_corrector->getLowPct();
    auto highP = ui->widget_image_saturation_light_corrector->getHighPct();
    auto gamma = ui->widget_image_saturation_light_corrector->getGamma();
    showRgbImage(band_data[idxR].data, band_data[idxG].data,
                 band_data[idxB].data, band_data[idxR].width,
                 band_data[idxR].height, lowP, highP, gamma);
}

void MainWindowSatelliteComparator::change_bands() {
    change_bands_and_show_image(m_sentinel_data);
}

void MainWindowSatelliteComparator::show_layer(const QString &id) {
    m_layers_search_result_items.value(id)->setVisible(true);
}

void MainWindowSatelliteComparator::hide_layer(const QString &id) {
    m_layers_search_result_items.value(id)->setVisible(false);
}

void MainWindowSatelliteComparator::remove_scene_layer(const QString &id) {
    qDebug() << "хотим удалить " << id;
    auto image_item = m_layers_search_result_items.value(id);

    if (image_item) {
        m_scene->removeItem(image_item);
        delete image_item;
        m_layers_search_result_items.remove(id);
        m_layer_legends.remove(id);
        qDebug() << "удалили " << id;
    }
}

void MainWindowSatelliteComparator::exportSearchResultToGeoTiff(
    const QString &id) {
    auto *item = m_layers_search_result_items.value(id);
    if (!item) return;

    sad::geoTransform geo;
    if (m_satelite_type != sad::TIME_ROW_LANDSAT_COMBINATION &&
        m_satelite_type != sad::TIME_ROW_SENTINEL_COMBINATION) {
        geo = m_geo;
    } else {
        geo = m_time_row_geo[0];
    }

    GeoTiffResultExporter::ExportOptions options;
    options.exportSubstrate = true;
    options.exportLegendPng = true;
    options.openFolderAfterSave = true;
    if (id.contains("change_detection")) {
        options.exportSubstrate = false;
        options.exportLegendPng = false;
    }
    if (id.contains("change_detection")) {
        options.exportSubstrate = false;
        options.exportLegendPng = false;
    }
    const GeoTiffClassLegend legend = m_layer_legends.value(id);

    // Полноразмерные старые результаты по умолчанию начинаются
    // в начале исходного снимка.
    options.rasterOrigin = QPoint(0, 0);

    const QVariant originData = item->data(kResultRasterOriginDataKey);

    if (originData.isValid()) {
        if (!originData.canConvert<QPoint>()) {
            QMessageBox::warning(this, tr("Экспорт"),
                                 tr("У результата повреждены данные "
                                    "о начале растра."));
            return;
        }

        const QPoint rasterOrigin = originData.toPoint();

        if (rasterOrigin.x() < 0 || rasterOrigin.y() < 0) {
            QMessageBox::warning(
                this, tr("Экспорт"),
                tr("У результата некорректное смещение растра."));
            return;
        }

        options.rasterOrigin = rasterOrigin;

    } else if (item->pixmap().size() != m_satellite_image.size()) {
        // Защита от экспорта старой маленькой маски,
        // созданной до добавления метаданных.
        // Не подставляем (0, 0) молча: это дало бы неверную привязку.
        QMessageBox::warning(this, tr("Экспорт"),
                             tr("У обрезанной маски не сохранено её положение "
                                "в исходном снимке.\n\n"
                                "Удалите этот результат и заново выполните "
                                "классификацию после обновления программы."));
        return;
    }

    GeoTiffResultExporter::exportSearchResult(item, id, geo, m_satellite_image,
                                              options, legend, this);
}

void MainWindowSatelliteComparator::add_roi_to_gui_list(const QString &id) {
    m_layer_roi_list->addItemToList(id, "Класс по умолчанию",
                                    QColor(Qt::yellow));
}

void MainWindowSatelliteComparator::show_roi_average(const QString &id) {
    auto polItem = ui->graphicsView_satellite_image->getPolygonById(id);
    auto points = ui->graphicsView_satellite_image->getPointsInsidePolygon(
        polItem, m_image_item);

    if (!m_sentinel_data.empty()) {
        QVector<double> ksys;
        int bands_number = m_sentinel_data.size();
        ksys.resize(bands_number);
        for (int i = 0; i < points.size(); ++i) {
            auto point = points[i];
            auto ksy = getSentinelKsy(point.x(), point.y());
            for (int j = 0; j < bands_number; ++j) {
                ksys[j] += ksy.second[j];
            }
        }
        double divisor = points.size();
        auto waves = getSentinelKsy(0, 0).first;
        std::transform(ksys.begin(), ksys.end(), ksys.begin(),
                       [divisor](double val) { return val / divisor; });
        QString text = "//BaseSentinelKSY\n";
        for (int i = 0; i < ksys.size(); ++i) {
            text += QString::number(waves[i]) + " " + QString::number(ksys[i]) +
                    "\n";
        }
        su::openInNotepad(text);
    }
}

void MainWindowSatelliteComparator::show_roi_average_cati(const QString &id) {
    auto polItem = ui->graphicsView_satellite_image->getPolygonById(id);
    auto points = ui->graphicsView_satellite_image->getPointsInsidePolygon(
        polItem, m_image_item);

    if (!m_sentinel_data.empty()) {
        auto waves = getSentinelWaves();
        QVector<double> ksys;
        ksys.resize(10);
        waves.resize(10);
        for (int i = 0; i < points.size(); ++i) {
            auto point = points[i];
            auto speya = getSentinelSpeyaValues(point.x(), point.y());
            speya.resize(10);
            auto cati = m_ac.calculateAlbedo(speya);

            for (int j = 0; j < 10; ++j) {
                ksys[j] += cati[j] / (double)points.size();
            }
        }
        QString text = "//CATI\n";
        for (int i = 0; i < ksys.size(); ++i) {
            text += QString::number(waves[i]) + " " + QString::number(ksys[i]) +
                    "\n";
        }
        su::openInNotepad(text);
    }
}

void MainWindowSatelliteComparator::show_roi_average_sen2cor(
    const QString &id) {
    auto polItem = ui->graphicsView_satellite_image->getPolygonById(id);
    auto points = ui->graphicsView_satellite_image->getPointsInsidePolygon(
        polItem, m_image_item);

    if (!m_sen2cor_data.empty()) {
        auto waves = getSentinelWaves();
        QVector<double> ksys;
        ksys.resize(10);
        waves.resize(10);
        for (int i = 0; i < points.size(); ++i) {
            auto point = points[i];
            auto sen2cor = getSen2CorKsy(point.x(), point.y());
            sen2cor.resize(10);

            for (int j = 0; j < 10; ++j) {
                ksys[j] += sen2cor[j] / (double)points.size();
            }
        }
        QString text = "//Sen2Cor\n";
        for (int i = 0; i < ksys.size(); ++i) {
            text += QString::number(waves[i]) + " " + QString::number(ksys[i]) +
                    "\n";
        }
        su::openInNotepad(text);
    } else {
        uts::showNoDataAvailable();
    }
}

void MainWindowSatelliteComparator::set_roi_average_for_cati(
    const QString &id) {
    auto polItem = ui->graphicsView_satellite_image->getPolygonById(id);
    auto points = ui->graphicsView_satellite_image->getPointsInsidePolygon(
        polItem, m_image_item);
    auto waves = getSentinelWaves();
    qDebug() << "set base pixel for CATI --------------------------->";
    if (!m_sentinel_data.empty()) {
        QVector<double> aver_speya;
        aver_speya.resize(10);
        for (int i = 0; i < points.size(); ++i) {
            auto point = points[i];
            auto speya = getSentinelSpeyaValues(point.x(), point.y());
            speya.resize(10);

            for (int j = 0; j < 10; ++j) {
                aver_speya[j] += speya[j] / (double)points.size();
            }
        }
        m_ac.updateBasePixel(aver_speya);
        QString text = "//Average Speya CATI\n";
        for (int i = 0; i < aver_speya.size(); ++i) {
            text += QString::number(waves[i]) + " " +
                    QString::number(aver_speya[i]) + "\n";
        }
        su::openInNotepad(text);
    }
}

void MainWindowSatelliteComparator::add_polygon_from_geo_route() {
    qDebug() << "Parsing geo route from clipboard.....";
    if (m_satellite_image.size().isEmpty()) {
        uts::showNoDataAvailable();
        return;
    }

    int xLim = m_satellite_image.width();
    int yLim = m_satellite_image.height();

    // Получаем текст из буфера обмена
    QString clipboardText = QApplication::clipboard()->text().trimmed();
    if (clipboardText.isEmpty()) {
        qWarning() << "Clipboard is empty!";
        uts::showClippboardIsEmpty();
        return;
    }

    QVector<QPoint> pixels;
    // Поддержка Qt 5 и Qt 6 для split
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    auto splitBehavior = Qt::SkipEmptyParts;
#else
    auto splitBehavior = QString::SplitBehavior::SkipEmptyParts;
#endif
    QStringList lines = clipboardText.split('\n', splitBehavior);
    for (const QString &line : lines) {
        // Разбиваем строку по пробельным символам
        QStringList coordinates = line.simplified().split(' ', splitBehavior);

        // Проверяем, что в строке ровно два числа (широта и долгота)
        if (coordinates.size() == 2) {
            bool okLat = false;
            bool okLon = false;

            double lat = coordinates[0].toDouble(&okLat);
            double lon = coordinates[1].toDouble(&okLon);

            if (okLat && okLon) {
                // Преобразуем гео-координаты в пиксели и округляем до QPoint

                sad::geoTransform geo;

                if (m_satelite_type == sad::TIME_ROW_SENTINEL_COMBINATION ||
                    m_satelite_type == sad::TIME_ROW_LANDSAT_COMBINATION)
                    geo = m_time_row_geo[0];
                else
                    geo = m_geo;

                QPointF pixelF = geoToPixel(lat, lon, geo);
                auto pixel = pixelF.toPoint();
                if (pixel.x() < 0 || pixel.x() > xLim || pixel.y() < 0 ||
                    pixel.y() > yLim) {
                    uts::showCorrdinateIsOutOfRange();
                    return;
                }
                pixels.append(pixel);
            } else {
                qWarning() << "Invalid number format in line:" << line;
            }
        } else {
            qWarning() << "Invalid line format (expected 2 numbers):" << line;
        }
    }

    // Если удалось распарсить точки, отправляем сигнал
    if (pixels.size() > 2) {
        emit setROIpolygonFromRoute(pixels);
    } else {
        uts::showWarnigMessage("Координаты некорректны.",
                               "Проверьте правильность заданных координат.");
    }
}

void MainWindowSatelliteComparator::send_roi_spectrs_to_matlab(
    const QString &id) {
    qDebug() << "слот для отправки спектрво в матлаб";

    MatlabAppController matlabApp;

    if (!matlabApp.isRunning()) {
        matlabApp.runIfNotRunning();
        uts::showWarnigMessage(
            "Внимание!",
            "Spectra classifier не был запущен. Дождитесь окончания его "
            "загрузки и повторите отправку спектров ");
        return;
    }

    // формируем спектры полигона
    auto polItem = ui->graphicsView_satellite_image->getPolygonById(id);
    auto points = ui->graphicsView_satellite_image->getPointsInsidePolygon(
        polItem, m_image_item);

    QVector<int> pixelsX(points.size());
    QVector<int> pixelsY(points.size());
    QVector<QVector<double>> specs(points.size());

    for (int i = 0; i < points.size(); ++i) {
        pixelsX[i] = points[i].x();
        pixelsY[i] = points[i].y();
        specs[i] = getKsyValues(pixelsX[i], pixelsY[i]);
    }
    auto waves = getWaves();

    // сохраняем Mat файл с данными
    QString exeDir = QCoreApplication::applicationDirPath();
    QString fullMatPath =
        exeDir + "/" + matlabAppDirRelativeName + "/" + matFileName;
    MatFilesOperator mat;
    mat.saveMultiSpecDataToMatFile(waves, pixelsX, pixelsY, specs, fullMatPath);

    // создаем json и отправляем его в matlab app
    QJsonObject params;
    params["matFilePath"] = fullMatPath;
    m_rpc->call("processMultiCamSpectra", QJsonValue(params));
}

void MainWindowSatelliteComparator::calculate_time_row_gradient(
    const QString &id) {
    if (m_time_row.empty()) {
        return;
    }

    const QString layerId = QString("DPHEATMAP_%1").arg(id);

    // Очистка старого слоя для этого же ROI:
    // remove_scene_layer удаляет со сцены и из m_layers_search_result_items,
    // а строку в GUI-списке надо удалить отдельно.
    if (m_layers_search_result_items.contains(layerId)) {
        remove_scene_layer(layerId);
        m_layer_gui_list->removeItemList(layerId);
    }

    auto gradientColors = iut::generateOrangeShades(m_time_row.size());

    qDebug() << "Time row gradient connection check....." << id;
    auto roi_item = ui->graphicsView_satellite_image->getPolygonById(id);
    if (!roi_item) {
        return;
    }

    QVector<QPointF> insidePoints;
    QRectF boundingRect =
        roi_item->mapToScene(roi_item->boundingRect()).boundingRect();
    QPolygonF polygon = roi_item->mapToScene(roi_item->polygon());

    qDebug() << "Bounding rect..." << boundingRect.left()
             << boundingRect.right();

    for (int x = static_cast<int>(boundingRect.left());
         x <= static_cast<int>(boundingRect.right()); ++x) {
        for (int y = static_cast<int>(boundingRect.top());
             y <= static_cast<int>(boundingRect.bottom()); ++y) {
            QPointF scenePoint(x, y);
            if (polygon.containsPoint(scenePoint, Qt::OddEvenFill)) {
                insidePoints.append(scenePoint);
            }
        }
    }

    int xSize = INT_MAX;
    int ySize = INT_MAX;
    for (int i = 0; i < m_time_row.size(); ++i) {
        if (xSize > m_time_row[i][0].width) {
            xSize = m_time_row[i][0].width;
        }
        if (ySize > m_time_row[i][0].height) {
            ySize = m_time_row[i][0].height;
        }
    }

    auto new_layer = new uchar[xSize * ySize * 4];
    std::memset(new_layer, 0, xSize * ySize * 4);

    for (int pi = 0; pi < insidePoints.size(); ++pi) {
        if (insidePoints[pi].x() >= xSize || insidePoints[pi].x() < 0) {
            continue;
        }
        if (insidePoints[pi].y() >= ySize || insidePoints[pi].y() < 0) {
            continue;
        }

        double latitude = 0.0;
        double longitude = 0.0;
        getGeoCoordinates(insidePoints[pi].x(), insidePoints[pi].y(),
                          m_time_row_geo[0], latitude, longitude, false);

        QVector<QPointF> mpoints(m_time_row.size());
        mpoints[0] = {insidePoints[pi].x(), insidePoints[pi].y()};

        bool badPoint = false;
        for (int i = 1; i < m_time_row.size(); ++i) {
            mpoints[i] = geoToPixel(latitude, longitude, m_time_row_geo[i]);
            if (mpoints[i].x() >= xSize || mpoints[i].x() < 0 ||
                mpoints[i].y() >= ySize || mpoints[i].y() < 0) {
                badPoint = true;
                break;
            }
        }
        if (badPoint) {
            continue;
        }

        auto ndvi_ndmi_indexes = getIndexesForTimeRow(mpoints);

        const int startColor =
            m_time_row[0][0].width * 4 * static_cast<int>(mpoints[0].y()) +
            static_cast<int>(mpoints[0].x()) * 4;

        QColor color;
        if (ndvi_ndmi_indexes.dp_ndvi == 0) {
            color = gradientColors[0];
        } else if (ndvi_ndmi_indexes.dp_ndvi == 1) {
            color = gradientColors[1];
        } else if (ndvi_ndmi_indexes.dp_ndvi == 2) {
            color = gradientColors[2];
        } else if (ndvi_ndmi_indexes.dp_ndvi == 3) {
            color = gradientColors[3];
        } else {
            continue;
        }

        new_layer[startColor] = color.red();
        new_layer[startColor + 1] = color.green();
        new_layer[startColor + 2] = color.blue();
        new_layer[startColor + 3] = 255;
    }

    auto cleanup = [](void *info) { delete[] static_cast<uchar *>(info); };
    auto img = QImage(new_layer, xSize, ySize, xSize * 4,
                      QImage::Format_RGBA8888, cleanup, new_layer);
    auto pixmap = QPixmap::fromImage(img);

    auto newimageitem = new QGraphicsPixmapItem(pixmap);
    newimageitem->setZValue(
        ui->graphicsView_satellite_image->getMaxZValue(m_scene));
    m_scene->addItem(newimageitem);

    m_layers_search_result_items.insert(layerId, newimageitem);
    m_layer_gui_list->addItemToList(
        layerId, buildGradientLegendTooltipDP(gradientColors),
        QColor(255, 165, 0), Qt::Checked);
    GeoTiffClassLegend orangeGradientLegend;
    for (int i = 0; i < 4 && i < gradientColors.size(); ++i) {
        orangeGradientLegend.append({gradientColors[i], dpGradientLabel(i)});
    }
    m_layer_legends.insert(layerId, orangeGradientLegend);
}

void MainWindowSatelliteComparator::processLayer(uchar *layer, int xSize,
                                                 int yStart, int yEnd,
                                                 const QVector<double> sample,
                                                 QColor color,
                                                 int offsetStart) {
    int offset = offsetStart;
    for (int y = yStart; y < yEnd; ++y) {
        for (int x = 0; x < xSize; ++x) {
            QVector<double> ksy;
            if (m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_8 ||
                m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_9) {
                ksy = getLandsat8Ksy(x, y);
            } else if (m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2A ||
                       m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2B ||
                       m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2C) {
                auto w_k = getSentinelKsy(x, y);
                ksy = w_k.second;
            }
            if (m_is_bekas) {
                size_t elems_to_copy = std::min(
                    static_cast<size_t>(ksy.size()),
                    static_cast<size_t>(
                        m_bekas_sample
                            .size()));  // TO DO DEFINE NUMBER OF CHANNELS
                std::vector<double> temp(ksy.begin(),
                                         ksy.begin() + elems_to_copy);
                ksy = QVector<double>::fromStdVector(temp);
            }

            double result = 999;
            if (m_comboBox_calculation_method->currentText() ==
                satc::spectral_angle) {
                result = calculateSpectralAngle(ksy, sample);
            } else if (m_comboBox_calculation_method->currentText() ==
                       satc::euclid_metrika) {
                result = euclideanDistance(ksy, sample);
            }

            // qDebug() << "FIND RESULT: " << result;

            layer[offset] = color.red();
            layer[offset + 1] = color.green();
            layer[offset + 2] = color.blue();
            layer[offset + 3] =
                result < euclid_param_spinbox->value() ? 255 : 0;

            offset += 4;
        }
    }
}

void MainWindowSatelliteComparator::initSentinelStructs() {
    m_sentinel_metadata.isHeaderValid = false;
    for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
        m_sentinel_metadata.sentinel_missed_channels[i] =
            true;  // Изначально считаем все каналы пропущенными
    }
    m_sentinel_sample = QVector<double>(12, 0.0);
    mask_for_sen2cor_data = nullptr;
}

void MainWindowSatelliteComparator::initLandsatStructs() {
    std::fill(std::begin(m_landsat9_missed_channels),
              std::end(m_landsat9_missed_channels), true);
    m_landsat9_sample = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
}

void MainWindowSatelliteComparator::setUpPreviewPlot() {
    m_preview_plot = new QCustomPlot_pro;
    m_preview_plot->setInteractions(QCP::iRangeDrag | QCP::iRangeZoom |
                                    QCP::iSelectPlottables |
                                    QCP::iSelectLegend);
    m_preview_plot->setFixedSize(400, 200);
    m_preview_plot->legend->setVisible(true);
    QCPGraph *graph_satellite = m_preview_plot->addGraph();
    m_preview_plot->xAxis->setRange(400, 2400);
    m_preview_plot->yAxis->setRange(-0.2, 1.2);
    m_preview_plot->xAxis->setLabel("Длина волны, nm");
    m_preview_plot->yAxis->setLabel("КСЯ");
    // Создаем заголовок
    title_satellite_name =
        new QCPTextElement(m_preview_plot, "", QFont("Arial", 10, QFont::Bold));
    m_preview_plot->plotLayout()->insertRow(0);
    m_preview_plot->plotLayout()->addElement(0, 0, title_satellite_name);
    graph_satellite->setScatterStyle(
        QCPScatterStyle(QCPScatterStyle::ssCircle, 5));
    QCPGraph *graph_device = m_preview_plot->addGraph();
    graph_device->setScatterStyle(
        QCPScatterStyle(QCPScatterStyle::ssCrossSquare, 5));
    m_preview_plot->graph(0)->setName("Курсорный");
    m_preview_plot->graph(1)->setName("Образец для поиска");
    m_preview_plot->graph(0)->setPen(QPen(Qt::blue));
    m_preview_plot->graph(1)->setPen(QPen(Qt::red));
}

void MainWindowSatelliteComparator::setUpToolWidget() {
    QWidget *widget_tools = new QWidget(ui->graphicsView_satellite_image);
    m_comboBox_calculation_method = new QComboBox;
    m_comboBox_calculation_method->addItems(
        {satc::euclid_metrika, satc::spectral_angle});

    m_layer_gui_list = new LayerSearchResultsList;
    connect(m_layer_gui_list, SIGNAL(showItem(const QString)),
            SLOT(show_layer(const QString)));
    connect(m_layer_gui_list, SIGNAL(hideItem(const QString)),
            SLOT(hide_layer(const QString)));
    connect(m_layer_gui_list, SIGNAL(removeItem(const QString)),
            SLOT(remove_scene_layer(const QString)));
    connect(m_layer_gui_list, SIGNAL(exportItemRequested(const QString)), this,
            SLOT(exportSearchResultToGeoTiff(const QString)));

    m_layer_roi_list = new LayerRoiList;
    ui->verticalLayout_roi->addWidget(m_layer_roi_list);
    connect(m_layer_roi_list, SIGNAL(showItem(const QString)),
            ui->graphicsView_satellite_image,
            SLOT(show_roi_layer(const QString)));
    connect(m_layer_roi_list, SIGNAL(hideItem(const QString)),
            ui->graphicsView_satellite_image,
            SLOT(hide_roi_layer(const QString)));
    connect(m_layer_roi_list, SIGNAL(removeItem(const QString)),
            ui->graphicsView_satellite_image,
            SLOT(remove_roi_scene_layer(const QString)));
    connect(m_layer_roi_list,
            SIGNAL(roi_color_changed(const QString, const QColor)),
            ui->graphicsView_satellite_image,
            SLOT(changeRoiColor(const QString, const QColor)));
    connect(m_layer_roi_list, SIGNAL(roi_item_selected(const QString)),
            ui->graphicsView_satellite_image,
            SLOT(setRoiSelectEffect(const QString)));
    connect(m_layer_roi_list, SIGNAL(roiPolygonAverage(const QString)), this,
            SLOT(show_roi_average(const QString)));
    connect(m_layer_roi_list, SIGNAL(roiPolygonAverageCATI(const QString)),
            this, SLOT(show_roi_average_cati(const QString)));
    connect(m_layer_roi_list, SIGNAL(saveCATIasGeoTiff(const QString)), this,
            SLOT(save_cati_as_geotiff(const QString)));

    connect(m_layer_roi_list, SIGNAL(roiPolygonAverageSen2Cor(const QString)),
            this, SLOT(show_roi_average_sen2cor(const QString)));

    connect(m_layer_roi_list, SIGNAL(roiPolygonAverageBaseCATI(const QString)),
            this, SLOT(set_roi_average_for_cati(const QString)));
    connect(m_layer_roi_list, SIGNAL(polygonForMatlabSelected(const QString)),
            this, SLOT(send_roi_spectrs_to_matlab(const QString)));
    connect(m_layer_roi_list, SIGNAL(createTimeRowGradient(const QString)),
            this, SLOT(calculate_time_row_gradient(const QString)));
    connect(m_layer_roi_list,
            SIGNAL(createTimeRowIndexesGradient(const QString)), this,
            SLOT(create_index_dynamic_maps(const QString)));
    connect(static_cast<LayerRoiList *>(m_layer_roi_list),
            &LayerRoiList::createTimeRowIndexesDynamics, this,
            &MainWindowSatelliteComparator::export_roi_indexes_dynamics);
    connect(m_layer_roi_list, SIGNAL(changeDetectionRegion(const QString)),
            this, SLOT(runChangeDetectionMethod(const QString)));

    QHBoxLayout *tool_root_layout = new QHBoxLayout;
    QVBoxLayout *toolLayOut = new QVBoxLayout;
    tool_root_layout->addLayout(toolLayOut);
    const QSize tool_element_size(30, 30);

    QPushButton *pushbutton_centerOn = new QPushButton;
    pushbutton_centerOn->setText("●");
    pushbutton_centerOn->setFixedSize(tool_element_size);

    QPushButton *zoomInButton = new QPushButton;
    zoomInButton->setText("+");
    zoomInButton->setFixedSize(tool_element_size);
    QPushButton *zoomOutButton = new QPushButton;
    zoomOutButton->setText("-");
    zoomOutButton->setFixedSize(tool_element_size);
    QPushButton *googleMap = new QPushButton;
    googleMap->setText("GM");
    googleMap->setFixedSize(tool_element_size);

    QPushButton *resetToRGB = new QPushButton;
    resetToRGB->setText("RC");
    resetToRGB->setFixedSize(tool_element_size);

    QVBoxLayout *euclid_layout = new QVBoxLayout;
    QSpacerItem *spacer1 =
        new QSpacerItem(20, 20, QSizePolicy::Expanding, QSizePolicy::Fixed);
    QSpacerItem *spacer2 =
        new QSpacerItem(20, 40, QSizePolicy::Expanding, QSizePolicy::Expanding);
    QPushButton *pushbutton_paint_samples = new QPushButton;
    pushbutton_paint_samples->setText("Запуск поиска");

    euclid_param_spinbox = new QDoubleSpinBox;
    euclid_layout->addWidget(m_comboBox_calculation_method);
    euclid_layout->addWidget(euclid_param_spinbox);
    euclid_layout->addItem(spacer1);
    euclid_layout->addWidget(pushbutton_paint_samples);
    euclid_layout->addItem(spacer2);
    euclid_param_spinbox->setMinimum(0.001);
    euclid_param_spinbox->setMaximum(100);
    euclid_param_spinbox->setSingleStep(0.001);
    euclid_param_spinbox->setValue(0.2);

    toolLayOut->addWidget(pushbutton_centerOn);
    toolLayOut->addWidget(zoomInButton);
    toolLayOut->addWidget(zoomOutButton);
    toolLayOut->addWidget(googleMap);
    toolLayOut->addWidget(resetToRGB);

    tool_root_layout->addWidget(m_preview_plot);
    widget_tools->setLayout(tool_root_layout);
    tool_root_layout->addLayout(euclid_layout);
    // tool_root_layout->addWidget(m_layer_gui_list);
    ui->verticalLayout_search_layers->addWidget(m_layer_gui_list);
    widget_tools->show();

    connect(pushbutton_centerOn, SIGNAL(clicked()), this,
            SLOT(centerSceneOnCrossSquare()));
    connect(zoomInButton, SIGNAL(clicked()), ui->graphicsView_satellite_image,
            SLOT(zoomIn()));
    connect(zoomOutButton, SIGNAL(clicked()), ui->graphicsView_satellite_image,
            SLOT(zoomOut()));
    connect(googleMap, SIGNAL(clicked()), this, SLOT(showGoogleMap()));
    connect(resetToRGB, SIGNAL(clicked()), this,
            SLOT(resetColorsToDefaultRGB()));
    connect(pushbutton_paint_samples, SIGNAL(clicked()), this,
            SLOT(findAreasUsingSelectedMetric()));
}

void MainWindowSatelliteComparator::makeConnectsForMenuActions() {
    connect(ui->actionBekas, SIGNAL(triggered()), this,
            SLOT(openBekasSpectraData()));
    connect(ui->actionOpenLandsat9Header, SIGNAL(triggered()), this,
            SLOT(openLandsat9HeaderData()));
    connect(ui->actionOpenLandsat8Header, SIGNAL(triggered()), this,
            SLOT(openLandsat8HeaderData()));
    connect(ui->actionOpenSentinel2, SIGNAL(triggered()), this,
            SLOT(openSentinel2_l2a_HeaderData()));

    connect(ui->action_LoadTimeRow, SIGNAL(triggered()), this,
            SLOT(openTimeRowData()));

    connect(ui->action_copy_geo_coords, &QAction::triggered, this, [this]() {
        if (std::isnan(m_lattitude) || std::isnan(m_longitude)) {
            uts::showNoDataAvailable();
            return;
        };
        QString text = QString("%1 %2").arg(m_lattitude).arg(m_longitude);
        QClipboard *clipboard = QApplication::clipboard();
        clipboard->setText(text);
        uts::showOkStatus();
    });

    connect(ui->action_copy_pixel_Speya, &QAction::triggered, this, [this]() {
        if (m_sentinel_data.empty() || m_x_image < 0 || m_y_image < 0) {
            uts::showNoDataAvailable();
            return;
        }
        auto speya = getSentinelSpeyaValues(m_x_image, m_y_image);
        auto waves = getWaves();
        QString text;
        for (int i = 0; i < speya.size(); ++i) {
            text.append(QString::number(waves[i]));
            text.append("\t");
            text.append(QString::number(speya[i]));
            if (i < speya.size() - 1) text.append("\n");
        }
        QClipboard *clipboard = QApplication::clipboard();
        clipboard->setText(text);
        uts::showOkStatus();
    });

    connect(ui->action_copy_pixel_Ksy, &QAction::triggered, this, [this]() {
        if (m_sentinel_data.empty() || m_x_image < 0 || m_y_image < 0) {
            uts::showNoDataAvailable();
            return;
        }
        auto ksy = getKsyValues(m_x_image, m_y_image);
        auto waves = getWaves();
        QString text;
        for (int i = 0; i < ksy.size(); ++i) {
            text.append(QString::number(waves[i]));
            text.append("\t");
            text.append(QString::number(ksy[i]));
            if (i < ksy.size() - 1) text.append("\n");
        }
        QClipboard *clipboard = QApplication::clipboard();
        clipboard->setText(text);
        uts::showOkStatus();
    });

    connect(ui->action_copy_pixel_image_coord, &QAction::triggered, this,
            [this]() {
                if (m_sentinel_data.empty() || m_x_image < 0 || m_y_image < 0) {
                    uts::showNoDataAvailable();
                    return;
                }
                QString text("%1 %2");
                QClipboard *clipboard = QApplication::clipboard();
                clipboard->setText(text.arg(m_x_image).arg(m_y_image));
                uts::showOkStatus();
            });

    connect(ui->action_spectral_indicies, &QAction::triggered, this,
            [this](bool checked) {
                if (checked) {
                    m_spectralDock->show();
                } else {
                    m_spectralDock->hide();
                }
            });

    connect(ui->actionTimeRowIndices, &QAction::triggered, this,
            [this](bool checked) {
                if (checked) {
                    m_time_row_spectralIndicesDock.show();
                } else {
                    m_time_row_spectralIndicesDock.hide();
                    ui->actionTimeRowIndices->setChecked(false);
                }
            });

    // m_acDock
    connect(ui->action_atm_correction, &QAction::triggered, this,
            [this](bool checked) {
                if (checked) {
                    m_acDock->show();
                } else {
                    m_acDock->hide();
                    ui->action_atm_correction->setChecked(false);
                }
            });

    connect(ui->action_speya, &QAction::triggered, this, [this](bool checked) {
        if (checked) {
            m_speyaDock->show();
        } else {
            m_speyaDock->hide();
        }
    });

    connect(ui->action_Sentinel2_loadCloudMask, &QAction::triggered, this,
            &MainWindowSatelliteComparator::loadMaskForSentinelMenu);
    connect(ui->actionSentinel2_TOA, &QAction::triggered, this,
            &MainWindowSatelliteComparator::loadSentinelTOA);
    connect(ui->actionSentinel2_L1C_60, &QAction::triggered, this,
            &MainWindowSatelliteComparator::loadSentinelTOA_60m);

    connect(ui->action_setCursorByGeoCoord, &QAction::triggered, this,
            &MainWindowSatelliteComparator::setCursorByGeo);
    ui->action_setCursorByGeoCoord->setShortcut(
        QKeySequence(Qt::CTRL | Qt::Key_F));
    ui->action_setCursorByGeoCoord->setShortcutContext(Qt::WindowShortcut);

    connect(ui->action_load_external_spectr, &QAction::triggered, this,
            &MainWindowSatelliteComparator::setExternalSampleFromClipboard);
    connect(ui->action_add_ROI_from_clippboard, &QAction::triggered, this,
            &MainWindowSatelliteComparator::add_polygon_from_geo_route);

    connect(ui->action_save_Sentinel_as_20_geotiff, &QAction::triggered, this,
            [this]() {
                QDateTime dt;
                const QString fileName =
                    dt.currentDateTime().toString("yyyyMMdd_hhmmss");
                const QString folderName = "exported_data";
                QString fullPath = folderName + "/" + fileName;
                QDir dir;
                if (!dir.exists(folderName)) dir.mkdir(folderName);
                if (!m_sentinel_data.empty()) {
                    saveSentinelToGeoTiff(m_sentinel_data, m_geo, fullPath);
                    uts::showInfoMessage(
                        "Успех",
                        "Файл записан на диск.\n Путь к файлу: " + fullPath);
                } else {
                    uts::showNoDataAvailable();
                }
            });
    connect(ui->action_load_ROI_from_shape, &QAction::triggered, this,
            &MainWindowSatelliteComparator::openShapeFile);
    connect(ui->action_save_ROI_to_ShapeFile, &QAction::triggered, this,
            &MainWindowSatelliteComparator::saveCheckedRoisToShapeFile);
}

void MainWindowSatelliteComparator::addBaseItemsToScene() {
    m_scene_text_item_metric_value->setDefaultTextColor(Qt::black);
    m_scene_text_item_metric_value->setFont(QFont("Arial", 12));
    m_scene_text_item_metric_value->setZValue(Z_INDEX_CROSS_SQUARE_CURSOR_TEXT);
    m_scene->addItem(m_scene_text_item_metric_value);
    m_scene_cross_square_item->setPos(0, 0);
    m_scene_cross_square_item->setVisible(false);
    m_scene_cross_square_item->setZValue(Z_INDEX_CROSS_SQUARE_CURSOR);
    m_scene->addItem(m_scene_cross_square_item);
}

void MainWindowSatelliteComparator::read_sentinel2_bands_data(
    QVector<sad::BAND_DATA> &data, const QString &root_path) {
    for (int i = 0; i < data.size(); ++i) {
        const QString &band_file_name = data[i].file_name;
        int xS = 0;
        int yS = 0;
        const QString fullPath = root_path + "/" + band_file_name + ".jp2";
        // qDebug() << "FullPathToJP2" << fullPath;
        // QFileInfo fi(fullPath);
        // qDebug() << "Path to JP2 exists..." << fi.exists();
        data[i].data = readTiff(fullPath, xS, yS);
        data[i].width = xS;
        data[i].height = yS;
        if (data[i].resolution_in_pixel_meters == "R10m") {
            qDebug() << "RESOLUTION 10 TO 20";
            int outX = xS / 2;
            int outY = yS / 2;
            // Выделяем буфер вручную
            uint16_t *buffer = new uint16_t[outX * outY];
            downsample_uint16(data[i].data, buffer, xS, yS);
            delete[] data[i].data;
            data[i].data = buffer;
            data[i].width = outX;
            data[i].height = outY;
        }

        if (data[i].resolution_in_pixel_meters == "R60m") {
            qDebug() << "RESOLUTION 60 TO 20";
            int outX = xS * 3;
            int outY = yS * 3;
            // Выделяем буфер вручную
            uint16_t *buffer = new uint16_t[outX * outY];
            upsample_by_3_uint16(data[i].data, buffer, xS, yS);

            delete[] data[i].data;
            data[i].data = buffer;
            data[i].width = outX;
            data[i].height = outY;
        }

        qDebug() << "Sentinel band" << data[i].gui_name
                 << "size:" << data[i].width << data[i].height;
        // if (data[i].width != xS) qDebug() << "WRONG X";
        // if (data[i].height != yS) qDebug() << "WRONG Y";
    }
}

void MainWindowSatelliteComparator::read_sentinel2_bands_data_60m(
    QVector<sad::BAND_DATA> &data, const QString &root_path) {
    for (int i = 0; i < data.size(); ++i) {
        const QString &band_file_name = data[i].file_name;
        int xS = 0;
        int yS = 0;
        const QString fullPath = root_path + "/" + band_file_name + ".jp2";
        data[i].data = readTiff(fullPath, xS, yS);
        data[i].width = xS;
        data[i].height = yS;
        if (data[i].resolution_in_pixel_meters == "R10m") {
            qDebug() << "RESOLUTION 10 TO 60";
            int outX = xS / 6;
            int outY = yS / 6;
            // Выделяем буфер вручную
            uint16_t *buffer = new uint16_t[outX * outY];
            downsample_10m_to_60m_uint16(data[i].data, buffer, xS, yS);
            delete[] data[i].data;
            data[i].data = buffer;
            data[i].width = outX;
            data[i].height = outY;
        }

        if (data[i].resolution_in_pixel_meters == "R20m") {
            qDebug() << "RESOLUTION 20 TO 60";
            int outX = xS / 3;
            int outY = yS / 3;
            // Выделяем буфер вручную
            uint16_t *buffer = new uint16_t[outX * outY];
            downsample_20m_to_60m_uint16(data[i].data, buffer, xS, yS);

            delete[] data[i].data;
            data[i].data = buffer;
            data[i].width = outX;
            data[i].height = outY;
        }

        qDebug() << "Sentinel band" << data[i].gui_name
                 << "size:" << data[i].width << data[i].height;
        // if (data[i].width != xS) qDebug() << "WRONG X";
        // if (data[i].height != yS) qDebug() << "WRONG Y";
    }
}

void MainWindowSatelliteComparator::gdal_start_driver() {
    QString dataPath = QApplication::applicationDirPath() + "/data";
    CPLSetConfigOption("GDAL_DATA", dataPath.toUtf8().constData());
    GDALAllRegister();
    CPLSetConfigOption("GDAL_NUM_THREADS", "ALL_CPUS");
    CPLSetConfigOption("OPENJPEG_NUM_THREADS", "AUTO");
    CPLSetConfigOption("GDAL_CACHEMAX", "512");
    CPLSetConfigOption("CPL_VSIL_USE_TEMP_FILE", "NO");
    CPLSetConfigOption("GDAL_JP2KAK_USE", "YES");
}

void MainWindowSatelliteComparator::gdal_close_driver() {
    GDALDestroyDriverManager();
}

QPair<QVector<double>, QVector<double>>
MainWindowSatelliteComparator::getSentinelKsy(const int x, const int y) {
    if (m_is_image_created == false) return {};
    if (m_sentinel_data.empty()) return {};
    int xSize = m_sentinel_data[0].width;
    int ySize = m_sentinel_data[0].height;
    if (x > xSize || y > ySize) return {};
    if (x < 0 || y < 0) return {};
    QVector<double> ksy;
    QVector<double> waves;
    for (int i = 0; i < m_sentinel_data.size(); ++i) {
        if (m_sentinel_data[i].height != ySize ||
            m_sentinel_data[i].width != xSize) {
            continue;
        };

        uint16_t value =
            m_sentinel_data[i].data[(y * xSize) + x] + SENTINEL_BASELINE_OFFSET;

        ksy.append(value / 10000.0);
        waves.append(m_sentinel_data[i].central_wave_length);
    }
    return {waves, ksy};
}

QVector<double> MainWindowSatelliteComparator::getSentinelWaves() {
    if (m_is_image_created == false) return {};
    if (m_sentinel_data.empty()) return {};
    QVector<double> waves;
    for (int i = 0; i < m_sentinel_data.size(); ++i) {
        waves.append(m_sentinel_data[i].central_wave_length);
    }
    return waves;
}

QVector<double> MainWindowSatelliteComparator::getSentinelKsyValues(
    const int x, const int y) {
    if (m_is_image_created == false) return {};
    if (m_sentinel_data.empty()) return {};
    int xSize = m_sentinel_data[0].width;
    int ySize = m_sentinel_data[0].height;
    if (x > xSize || y > ySize) return {};
    if (x < 0 || y < 0) return {};
    QVector<double> ksy;
    for (int i = 0; i < m_sentinel_data.size(); ++i) {
        if (m_sentinel_data[i].height != ySize ||
            m_sentinel_data[i].width != xSize) {
            continue;
        };
        uint16_t value = m_sentinel_data[i].data[(y * xSize) + x];
        ksy.append((value - 1000) / 10000.0);  // OFFSET
    }
    return ksy;
}

QVector<double> MainWindowSatelliteComparator::getSen2CorKsy(const int x,
                                                             const int y) {
    if (m_is_image_created == false) return {};
    if (m_sen2cor_data.empty()) return {};
    int xSize = m_sen2cor_data[0].width;
    int ySize = m_sen2cor_data[0].height;
    if (x > xSize || y > ySize) return {};
    if (x < 0 || y < 0) return {};
    QVector<double> ksy;
    for (int i = 0; i < m_sen2cor_data.size(); ++i) {
        if (m_sen2cor_data[i].height != ySize ||
            m_sen2cor_data[i].width != xSize) {
            continue;
        };
        uint16_t value = m_sen2cor_data[i].data[(y * xSize) + x];
        ksy.append((value + SENTINEL_BASELINE_Sen2Cor_OFFSET) /
                   10000.0);  // OFFSET
    }
    return ksy;
}

QVector<double> MainWindowSatelliteComparator::getSentinelSpeyaValues(
    const int x, const int y) {
    if (m_is_image_created == false) return {};
    if (m_sentinel_data.empty()) return {};
    int xSize = m_sentinel_data[0].width;
    int ySize = m_sentinel_data[0].height;
    if (x > xSize || y > ySize) return {};
    if (x < 0 || y < 0) return {};
    QVector<double> speya_values;
    for (int i = 0; i < m_sentinel_data.size(); ++i) {
        if (m_sentinel_data[i].height != ySize ||
            m_sentinel_data[i].width != xSize) {
            continue;
        };

        uint16_t value =
            m_sentinel_data[i].data[(y * xSize) + x] + SENTINEL_BASELINE_OFFSET;
        double speya = sam::calculateSpeyaFromSentinelDN(
            value, m_sentinel_data[i].solar_irradiance,
            m_sentinel_metadata.cosSunZenithAngle);
        speya_values.append(speya);
    }
    return speya_values;
}

QVector<double> MainWindowSatelliteComparator::getKsyValues(const int x,
                                                            const int y) {
    QVector<double> data;
    if (m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_8 ||
        m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_9) {
        data = getLandsat8Ksy(x, y);
    } else if (m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2A ||
               m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2B ||
               m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2C) {
        data = getSentinelKsyValues(x, y);
    }
    return data;
}

QVector<double> MainWindowSatelliteComparator::getWaves() {
    QVector<double> waves;
    if (m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_8 ||
        m_satelite_type == sad::SATELLITE_TYPE::LANDSAT_9) {
        waves = waves_landsat9;
    } else if (m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2A ||
               m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2B ||
               m_satelite_type == sad::SATELLITE_TYPE::SENTINEL_2C) {
        waves = getSentinelWaves();
    }
    return waves;
}

void MainWindowSatelliteComparator::clear_satellite_data() {
    if (m_sentinel_data.empty()) return;
    for (int i = 0; i < m_sentinel_data.size(); ++i) {
        auto data = m_sentinel_data[i].data;
        if (data) delete[] data;
    }
    m_sentinel_data.clear();
}

void MainWindowSatelliteComparator::clear_all_layers() {
    if (m_layers_search_result_items.empty()) return;
    for (auto it = m_layers_search_result_items.constBegin();
         it != m_layers_search_result_items.constEnd(); ++it) {
        QString key = it.key();
        remove_scene_layer(key);
    }
    m_layer_gui_list->clear();
    m_layers_search_result_items.clear();
}

QHash<QString, sad::geoTransform>
MainWindowSatelliteComparator::extractGeoPositions(const QString &xmlFilePath) {
    QHash<QString, sad::geoTransform> positions;

    QFile file(xmlFilePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qWarning() << "Не удалось открыть файл:" << xmlFilePath;
        return positions;
    }

    QDomDocument doc;
    if (!doc.setContent(&file)) {
        qWarning() << "Ошибка парсинга XML";
        file.close();
        return positions;
    }
    file.close();

    QDomNodeList geoNodes = doc.elementsByTagName("Geoposition");
    for (int i = 0; i < geoNodes.count(); ++i) {
        QDomElement geoElem = geoNodes.at(i).toElement();
        QString resolution = geoElem.attribute("resolution");

        sad::geoTransform pos;
        pos.ulX = geoElem.firstChildElement("ULX").text().toDouble();
        pos.ulY = geoElem.firstChildElement("ULY").text().toDouble();
        positions.insert(resolution, pos);
    }

    return positions;
}

int MainWindowSatelliteComparator::extractUTMZoneFromXML(
    const QString &xmlFilePath, sad::geoTransform &gt) {
    QFile file(xmlFilePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qWarning() << "Не удалось открыть файл:" << xmlFilePath;
        return -1;
    }

    QDomDocument doc;
    if (!doc.setContent(&file)) {
        qWarning() << "Ошибка парсинга XML";
        file.close();
        return -1;
    }
    file.close();

    QDomNodeList nodes = doc.elementsByTagName("HORIZONTAL_CS_NAME");
    if (nodes.isEmpty()) {
        qWarning() << "Тег <HORIZONTAL_CS_NAME> не найден";
        return -1;
    }

    QString csName = nodes.at(0).toElement().text();
    // Берем самый последний символ строки
    QChar lastChar = csName.at(csName.length() - 1);
    if (lastChar == 'N') {
        gt.isNorth = true;
    } else if (lastChar == 'S') {
        gt.isNorth = false;
    }
    QRegularExpression re("zone\\s*(\\d+)");
    QRegularExpressionMatch match = re.match(csName);

    if (match.hasMatch()) {
        return match.captured(1).toInt();  // Возвращает номер зоны
    }

    qWarning() << "UTM зона не найдена в строке:" << csName;
    return -1;
}

QDateTime MainWindowSatelliteComparator::getDateTimeFromXML(
    const QString &xmlFilePath) {
    QFile file(xmlFilePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qWarning() << "Не удалось открыть файл:" << xmlFilePath;
        return QDateTime();
    }
    QDomDocument doc;
    if (!doc.setContent(&file)) {
        qWarning() << "Ошибка парсинга XML";
        file.close();
        return QDateTime();
    }
    file.close();

    QDomNodeList nodes = doc.elementsByTagName("SENSING_TIME");
    QString date_time = nodes.at(0).toElement().text();

    QDate date = QDate::fromString(date_time.mid(0, 10), "yyyy-MM-dd");
    QString timePart = date_time.mid(11, 12);
    QTime time = QTime::fromString(timePart, "HH:mm:ss.zzz");
    QDateTime dt(date, time);

    return dt;
}

QImage MainWindowSatelliteComparator::createModifiedImage(const QImage &img,
                                                          double coefSat,
                                                          double coefLight) {
    QImage adjusted =
        img.convertToFormat(QImage::Format_ARGB32_Premultiplied).copy();
    const int pixelCount = adjusted.width() * adjusted.height();
    QRgb *pixels = reinterpret_cast<QRgb *>(adjusted.bits());

    const int threadCount = std::thread::hardware_concurrency();
    const int chunkSize = pixelCount / threadCount;

    std::vector<std::future<void>> futures;
    for (int i = 0; i < threadCount; ++i) {
        int start = i * chunkSize;
        int end = (i == threadCount - 1) ? pixelCount : start + chunkSize;
        futures.push_back(std::async(std::launch::async, [=] {
            for (int j = start; j < end; ++j) {
                QColor color(pixels[j]);
                qreal h, s, l;
                color.getHslF(&h, &s, &l);
                s = qBound(0.0, s * coefSat, 1.0);
                l = qBound(0.0, l * coefLight, 1.0);
                color.setHslF(h, s, l);
                pixels[j] = color.rgba();
            }
        }));
    }

    for (auto &f : futures) f.wait();
    return adjusted;
}

void MainWindowSatelliteComparator::initUdpRpcConnection() {
    // Читаем конфиг рядом с exe
    QString configPath = NETWORK_CONFIG_FILE_NAME;
    qDebug() << "Config path:" << configPath;
    qDebug() << "File exists:" << QFile::exists(configPath);
    QSettings settings(configPath, QSettings::IniFormat);

    quint16 localPort = settings.value("Network/cpp_local_port", 5001).toUInt();
    quint16 matlabPort = settings.value("Network/matlab_port", 5000).toUInt();
    QString host = settings.value("Network/host", "127.0.0.1").toString();

    m_rpc = new UdpJsonRpc(localPort, QHostAddress(host), matlabPort, this);

    // Регистрируем методы, которые может вызывать Matlab app.
    m_rpc->registerMethod("processClassifiedBecasSpectra",
                          [this](const QJsonValue &params) -> QJsonValue {
                              qDebug() << "processClassifiedBecasSpectra";
                              QVariantMap map = params.toVariant().toMap();
                              processpClassifiedBecasSpectraMatlabRequest(map);
                              return NULL;
                          });
    m_rpc->registerMethod("processClassifiedMultispec",
                          [this](const QJsonValue &params) -> QJsonValue {
                              qDebug() << "processClassifiedMultispec";
                              QVariantMap map = params.toVariant().toMap();
                              processpClassifiedMultiSpecMatlabRequest(map);
                              return NULL;
                          });

    // Подключаем сигнал получения результата к слоту обработки
    connect(m_rpc, &UdpJsonRpc::resultReady, this,
            &MainWindowSatelliteComparator::handleJsonRpcResult);
}

QVector<sad::BAND_DATA>
MainWindowSatelliteComparator::getDataFromJsonForLandsat8_9_TimeRow(
    const QString &headerName, sad::LANDSAT_METADATA_FILE &landsat_metadata,
    sad::geoTransform &gt) {
    QJsonObject jo;
    QVector<sad::BAND_DATA> bands_data;
    jsn::getJsonObjectFromFile(headerName, jo);

    QFileInfo fi(headerName);
    m_root_path = fi.path();
    const QString extension = fi.completeSuffix();

    if (extension == "json") {
        if (jo.contains("LANDSAT_METADATA_FILE")) {
            QJsonObject image_attributes =
                jsn::getValueByPath(
                    jo, {"LANDSAT_METADATA_FILE", "IMAGE_ATTRIBUTES"})
                    .toObject();
            landsat_metadata.image_attributes.spacecraft_id =
                image_attributes.value("SPACECRAFT_ID").toString();
            QString date_acquired =
                image_attributes.value("DATE_ACQUIRED").toString();
            landsat_metadata.image_attributes.date_acquired = date_acquired;
            QDate date{QDate::fromString(date_acquired, "yyyy-MM-dd")};
            QString timeStr = image_attributes.value("SCENE_CENTER_TIME")
                                  .toString()
                                  .remove('Z');

            int dotIndex = timeStr.indexOf('.');
            if (dotIndex != -1 && timeStr.length() > dotIndex + 4) {
                timeStr = timeStr.left(dotIndex + 4);
            }

            QTime time = {QTime::fromString(timeStr, "hh:mm:ss.zzz")};
            // qDebug()<<date.toString("yyyy-MM-dd")<<time.toString("---->
            // hh:mm:ss.zzz");
            QJsonValue value = jsn::getValueByPath(
                jo, {"LANDSAT_METADATA_FILE", "PRODUCT_CONTENTS"});
            QJsonValue radiance_value = jsn::getValueByPath(
                jo, {"LANDSAT_METADATA_FILE",
                     "LEVEL2_SURFACE_REFLECTANCE_PARAMETERS"});
            QJsonObject check_bands = value.toObject();
            QJsonObject radiance = radiance_value.toObject();
            QJsonObject projection =
                jsn::getValueByPath(
                    jo, {"LANDSAT_METADATA_FILE", "PROJECTION_ATTRIBUTES"})
                    .toObject();
            gt = getGeo(jo);
            landsat_metadata.projection_attributes.utm_zone =
                projection["UTM_ZONE"].toString().toDouble();
            landsat_metadata.projection_attributes
                .corner_ul_projection_x_product =
                projection["CORNER_UL_PROJECTION_X_PRODUCT"]
                    .toString()
                    .toDouble();
            landsat_metadata.projection_attributes
                .corner_ul_projection_y_product =
                projection["CORNER_UL_PROJECTION_Y_PRODUCT"]
                    .toString()
                    .toDouble();
            landsat_metadata.projection_attributes.grid_cell_size_reflective =
                projection["GRID_CELL_SIZE_REFLECTIVE"].toString().toDouble();
            QDateTime dt(date, time);
            m_time_row_dates_unix_time.first.push_back(dt.toSecsSinceEpoch());
            m_time_row_dates_unix_time.second.push_back(
                date.toString("yyyy_MM_dd"));
            for (int i = 0; i < LANDSAT_BANDS_NUMBER; ++i) {
                auto sorted_order_index =
                    sad::sorted_landsat_bands_order_by_wavelength[i];
                if (check_bands
                        .value(sad::landsat9_bands_keys[sorted_order_index])
                        .isUndefined()) {
                    continue;
                }
                sad::BAND_DATA bd;
                auto band_file_name =
                    check_bands[sad::landsat9_bands_keys[sorted_order_index]]
                        .toString();
                int xS = 0;
                int yS = 0;
                bd.gui_name = sad::landsat_bands_gui_names[sorted_order_index];
                bd.data = readTiff(fi.path() + "/" + band_file_name, xS, yS);
                bd.width = xS;
                bd.height = yS;
                double mult_refl = radiance[sad::landsat9_mult_reflectence_keys
                                                [sorted_order_index]]
                                       .toString()
                                       .toDouble();
                double add_refl =
                    radiance
                        [sad::landsat9_add_reflectence_keys[sorted_order_index]]
                            .toString()
                            .toDouble();
                bd.reflectance_mult = mult_refl;
                bd.reflectance_add = add_refl;
                bd.central_wave_length =
                    sad::landsat_central_wavelengths[sorted_order_index];
                bands_data.append(bd);
            }
        }
    }

    return bands_data;
}

QVector<sad::BAND_DATA>
MainWindowSatelliteComparator::getDataForSentinel_TimeRow(
    const QString &headerName, sad::SATELLITE_TYPE st,
    sad::SENTINEL_METADATA &metadata, sad::geoTransform &gt) {
    QVector<sad::BAND_DATA> bands_data;
    QFile file(headerName);
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "Не удалось открыть файл Sentinel XML";
        return {};
    }

    QDomDocument doc;
    if (!doc.setContent(&file)) {
        qWarning() << "Ошибка разбора XML";
        file.close();
        return {};
    }
    file.close();
    QFileInfo fi(headerName);
    m_root_path = fi.path();

    qDebug() << "sentinel time row rooth path: --->" << m_root_path;

    QStringList imageFiles;
    QDomNodeList imageNodes = doc.elementsByTagName("IMAGE_FILE");
    for (int i = 0; i < imageNodes.count(); ++i) {
        QDomNode node = imageNodes.at(i);
        imageFiles << node.toElement().text();
    }
    QStringList filteredFiles;

    for (const QString &file : qAsConst(imageFiles)) {
        for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
            // Ищем точное вхождение ключа как часть имени файла
            if (file.contains("_" + sad::sentinel_bands_keys[i] + "_")) {
                filteredFiles << file;
                break;  // нашли — переходим к следующему файлу
            }
        }
    }
    QStringList finalFiles;
    QMap<QString, QString> bestResolutionForBand;
    const QStringList priorityOrder = {"R20m", "R10m", "R60m"};

    // Для каждого band ищем путь с наивысшим приоритетом по разрешению
    for (const QString &bandKey : sad::sentinel_bands_keys) {
        for (const QString &resolution : priorityOrder) {
            for (const QString &file : qAsConst(filteredFiles)) {
                if (file.contains(resolution) &&
                    file.contains("_" + bandKey + "_")) {
                    bestResolutionForBand[bandKey] = file;
                    break;  // нашли лучший — переходим к следующему band
                }
            }
            if (bestResolutionForBand.contains(bandKey))
                break;  // если уже найден — не ищем в меньших разрешениях
        }
    }

    // Собираем финальный список
    finalFiles = bestResolutionForBand.values();

    qDebug() << finalFiles;

    for (const QString &file : qAsConst(finalFiles)) {
        for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
            if (file.contains("_" + sad::sentinel_bands_keys[i] + "_")) {
                metadata.sentinel_missed_channels[i] =
                    false;  // Канал найден — не пропущен
                metadata.files[i] = file;
                break;
            }
        }
    }

    QList<QString> availableBandNames;
    QString gui_channels[SENTINEL_BANDS_NUMBER];
    double central_waves[SENTINEL_BANDS_NUMBER];
    if (st == sad::SENTINEL_2A) {
        copyQStringArray(sad::sentinel_2A_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2A_central_wave_lengths,
                  sad::sentinel_2A_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    } else if (st == sad::SENTINEL_2B) {
        copyQStringArray(sad::sentinel_2B_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2B_central_wave_lengths,
                  sad::sentinel_2B_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    }

    for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
        if (!metadata.sentinel_missed_channels[i]) {
            if (gui_channels[i].contains("WV")) continue;
            availableBandNames << gui_channels[i];
            sad::BAND_DATA data;
            data.gui_name = gui_channels[i];
            data.central_wave_length = central_waves[i];
            data.file_name = metadata.files[i];

            bool isResolutionMissed = true;
            for (const QString &resolution : priorityOrder) {
                if (data.file_name.contains(resolution)) {
                    data.resolution_in_pixel_meters = resolution;
                    data.width =
                        sad::sentinel_resolutions.value(resolution).first;
                    data.height =
                        sad::sentinel_resolutions.value(resolution).second;
                    isResolutionMissed = false;
                    qDebug() << "r, w, h: " << data.resolution_in_pixel_meters
                             << data.width << data.height;
                    break;
                };
            }
            if (isResolutionMissed) {
                qDebug() << "<--------------------- NO RESOLUTION EXCEPTION "
                            "!!!------------------>";
                continue;
            }
            bands_data.append(data);
        }
    }

    read_sentinel2_bands_data(bands_data, m_root_path);

    QHash<QString, sad::geoTransform> sentinel_geo;
    if (finalFiles.empty() == false) {
        QFileInfo finfo(m_root_path + "/" + finalFiles[0] + ".jp2");
        QDir dir(finfo.absolutePath());
        dir.cdUp();
        dir.cdUp();
        const QString geo_file = dir.path() + "/MTD_TL.xml";
        fi.setFile(geo_file);
        auto xml_doc = fi.absoluteFilePath();
        // qDebug()<<xml_doc<<"--->"<<fi.exists();
        gt.utmZone = extractUTMZoneFromXML(xml_doc, gt);
        sentinel_geo = extractGeoPositions(xml_doc);
        QDateTime dt = getDateTimeFromXML(xml_doc);
        metadata.date_time_capture = dt;
        bool isOffset = isOffsetRequired(dt);
        metadata.BASE_LINE_OFFSET = isOffset;
        if (isOffset) metadata.BASE_LINE_OFFSET = -1000;
        metadata.image_attributes.date_acquired =
            dt.toString("yyyy/MM/dd hh:mm:s");
        m_time_row_dates_unix_time.first.push_back(dt.toSecsSinceEpoch());
        m_time_row_dates_unix_time.second.push_back(dt.toString("yyyy_MM_dd"));

        gt.ulX = sentinel_geo["20"].ulX;
        gt.ulY = sentinel_geo["20"].ulY;
        gt.resX = 20;
        gt.resY = -20;
    }

    return bands_data;
}

sad::geoTransform MainWindowSatelliteComparator::getGeo(const QJsonObject &jo) {
    sad::geoTransform gt;
    QJsonObject projection = jsn::getValueByPath(jo, {"LANDSAT_METADATA_FILE",
                                                      "PROJECTION_ATTRIBUTES"})
                                 .toObject();
    gt.utmZone = projection["UTM_ZONE"].toString().toDouble();
    gt.ulX = projection["CORNER_UL_PROJECTION_X_PRODUCT"].toString().toDouble();
    gt.ulY = projection["CORNER_UL_PROJECTION_Y_PRODUCT"].toString().toDouble();
    gt.resX = projection["GRID_CELL_SIZE_REFLECTIVE"].toString().toDouble();
    gt.resY = -gt.resX;
    return gt;
}

QVector<QImage> MainWindowSatelliteComparator::get_cropedImages_for_time_row(
    const QVector<QVector<sad::BAND_DATA>> &m_time_row,
    sad::SATELLITE_TYPE st) {
    if (m_time_row.empty()) return {QImage()};

    double lowPct = ui->widget_image_saturation_light_corrector->getLowPct();
    double highPct = ui->widget_image_saturation_light_corrector->getHighPct();
    double gamma = ui->widget_image_saturation_light_corrector->getGamma();
    QVector<QPair<int, int>> w_h;
    for (int i = 0; i < m_time_row.size(); ++i) {
        const int w = m_time_row[i][0].width;
        const int h = m_time_row[i][0].height;
        w_h.append(qMakePair(w, h));
        // qDebug() << "width-height: " << w << "----" << h;
    }
    const int w = m_time_row[0][0].width;
    const int h = m_time_row[0][0].height;

    // --- Собираем все каналы R, G, B со всех снимков ---
    std::vector<const uint16_t *> allR, allG, allB;
    for (const auto &bands : m_time_row) {
        if (bands.size() < 4) continue;
        allR.push_back(bands[3].data);
        allG.push_back(bands[2].data);
        allB.push_back(bands[1].data);
        if (st == sad::SATELLITE_TYPE::TIME_ROW_LANDSAT_COMBINATION) break;
    }

    // --- Вычисляем единые границы по всему ряду ---
    uint16_t ploR, phiR, ploG, phiG, ploB, phiB;
    computePercentileLimitsGlobal(allR, w, h, lowPct, highPct, ploR, phiR);
    computePercentileLimitsGlobal(allG, w, h, lowPct, highPct, ploG, phiG);
    computePercentileLimitsGlobal(allB, w, h, lowPct, highPct, ploB, phiB);

    // --- Рендерим каждый снимок с одинаковыми границами ---
    QVector<QImage> images;
    int index = 0;
    for (const auto &bands : m_time_row) {
        if (bands.size() < 4) continue;
        int width = w_h[index].first;
        int height = w_h[index].second;
        QImage img = buildRgbPercentileFixed(
            bands[3].data, bands[2].data, bands[1].data, width, height, ploR,
            phiR, ploG, phiG, ploB, phiB, gamma, nullptr);
        if (!img.isNull()) images.push_back(img);
        ++index;
    }
    return images;
}

void MainWindowSatelliteComparator::showTimeRowIndexesDataViaPlot(
    QVector<double> &&ndvis, QVector<double> &&ndmis) {
    if (!time_row_indexes_plot) return;
    QCPGraph *qcpg_ndvi;
    QCPGraph *qcpg_ndmi;
    if (time_row_indexes_plot->graphCount() == 0) {
        qcpg_ndvi = time_row_indexes_plot->addGraph();
        qcpg_ndmi = time_row_indexes_plot->addGraph();
        QColor ndvi_color(Qt::green);
        QColor ndmi_color(Qt::blue);
        qcpg_ndvi->setPen(QPen(ndvi_color));
        qcpg_ndmi->setPen(QPen(ndmi_color));
        qcpg_ndvi->setScatterStyle(QCPScatterStyle(QCPScatterStyle::ssCircle,
                                                   QPen(ndvi_color),
                                                   QBrush(ndvi_color), 10));
        qcpg_ndmi->setScatterStyle(QCPScatterStyle(QCPScatterStyle::ssCircle,
                                                   QPen(ndmi_color),
                                                   QBrush(ndmi_color), 10));

        qcpg_ndmi->setName("NDMI");
        qcpg_ndvi->setName("NDVI");
        QSharedPointer<QCPAxisTickerText> dateTicker(new QCPAxisTickerText);
        dateTicker->addTicks(m_time_row_dates_unix_time.first,
                             m_time_row_dates_unix_time.second);
        time_row_indexes_plot->xAxis->setTicker(dateTicker);

        auto *yTicker = new QCPAxisTickerFixed;
        yTicker->setTickStep(0.1);
        yTicker->setTickOrigin(0.0);
        time_row_indexes_plot->yAxis->setTicker(
            QSharedPointer<QCPAxisTickerFixed>(yTicker));
    }
    time_row_indexes_plot->graph(0)->data().clear();
    time_row_indexes_plot->graph(1)->data().clear();
    time_row_indexes_plot->graph(0)->setData(m_time_row_dates_unix_time.first,
                                             ndvis);
    time_row_indexes_plot->graph(1)->setData(m_time_row_dates_unix_time.first,
                                             ndmis);
    time_row_indexes_plot->xAxis->rescale(true);
    time_row_indexes_plot->replot();

    if (time_row_indexes_plot->isHidden()) time_row_indexes_plot->show();
}

bool MainWindowSatelliteComparator::isDataCloudShadow_OK(
    QVector<QPointF> &points) {
    if (points.size() != m_time_row_qa_mask.size()) {
        return false;
    }

    for (int i = 0; i < points.size(); ++i) {
        const int x = static_cast<int>(points[i].x());
        const int y = static_cast<int>(points[i].y());

        if (x < 0 || y < 0) {
            return false;
        }

        const auto &qa = m_time_row_qa_mask[i];

        if (m_satelite_type == sad::TIME_ROW_LANDSAT_COMBINATION) {
            if (!qa.data) {
                return false;
            }
            if (x >= qa.width || y >= qa.height) {
                return false;
            }

            const uint16_t value = qa.data[y * qa.width + x];

            const bool isFill = value & (1 << 0);
            const bool isCloud = value & (1 << 3);
            const bool isShadow = value & (1 << 4);

            if (isFill || isCloud || isShadow) {
                return false;
            }
        } else if (m_satelite_type == sad::TIME_ROW_SENTINEL_COMBINATION) {
            if (!qa.data || !qa.scl_data) {
                return false;
            }

            if (x >= qa.width || y >= qa.height) {
                return false;
            }
            if (x >= qa.scl_width || y >= qa.scl_height) {
                return false;
            }

            const uint16_t cloudProb = qa.data[y * qa.width + x];
            const uint16_t scl = qa.scl_data[y * qa.scl_width + x];

            if (cloudProb > 5) {
                return false;
            }

            if (scl == 3) {  // cloud shadow
                return false;
            }

            if (scl == 8 || scl == 9 || scl == 10) {  // cloud / cirrus
                return false;
            }
        }
    }

    return true;
}

void MainWindowSatelliteComparator::paintTimeRowBadForest(const QColor &color) {
    Q_UNUSED(color)
    QTime time;
    time.start();
    qDebug() << "time row paint image foo";

    if (m_time_row.empty()) return;

    int xSize = INT_MAX;
    int ySize = INT_MAX;

    for (int i = 0; i < m_time_row.size(); ++i) {
        if (xSize > m_time_row[i][0].width) xSize = m_time_row[i][0].width;
        if (ySize > m_time_row[i][0].height) ySize = m_time_row[i][0].height;
    }

    QVector<QPointF> m_points(m_time_row.size());
    double latitude = 0.0;
    double longitude = 0.0;

    auto new_layer = new uchar[xSize * ySize * 4];
    int offset = 0;

    for (int y = 0; y < ySize; ++y) {
        for (int x = 0; x < xSize; ++x) {
            base_pixel_geo->getGeoCoordinates(x, y, latitude, longitude);
            m_points[0] = QPoint(x, y);
            for (int i = 1; i < m_time_row.size(); ++i) {
                m_points[i] =
                    geoToPixel(latitude, longitude, m_time_row_geo[i]);
            }
            if (!isDataCloudShadow_OK(m_points)) {
                new_layer[offset] = color.red();
                new_layer[offset + 1] = color.green();
                new_layer[offset + 2] = color.blue();
                new_layer[offset + 3] = 255;
            } else {
                new_layer[offset] = color.red();
                new_layer[offset + 1] = color.green();
                new_layer[offset + 2] = color.blue();
                new_layer[offset + 3] = 0;
            };
            offset += 4;
        }
    }

    auto cleanup = [](void *info) { delete[] static_cast<uchar *>(info); };
    auto img = QImage(new_layer, xSize, ySize, xSize * 4,
                      QImage::Format_RGBA8888, cleanup, new_layer);
    auto pixmap = QPixmap::fromImage(img);
    auto new_image_item = new QGraphicsPixmapItem(pixmap);
    new_image_item->setZValue(
        ui->graphicsView_satellite_image->getMaxZValue(m_scene));
    m_scene->addItem(new_image_item);

    m_layers_search_result_items.insert("COMMON_TIME_ROW_MASK", new_image_item);
    m_layer_gui_list->addItemToList("COMMON_TIME_ROW_MASK", "", color);

    auto elapsedMs = time.elapsed();

    int hours = elapsedMs / (1000 * 60 * 60);
    int minutes = (elapsedMs / (1000 * 60)) % 60;
    int seconds = (elapsedMs / 1000) % 60;
    int milliseconds = elapsedMs % 1000;

    qDebug() << QString("Время выполнения: %1 ч %2 мин %3 сек %4 мс")
                    .arg(hours)
                    .arg(minutes)
                    .arg(seconds)
                    .arg(milliseconds);
}

sad::NDMI_NDVI_TIME_ROW MainWindowSatelliteComparator::getIndexesForTimeRow(
    const QVector<QPointF> &points) {
    int red_band_index = 0;
    int nir_band_index = 0;
    int swir1_index = 0;

    if (m_satelite_type == sad::TIME_ROW_LANDSAT_COMBINATION) {
        red_band_index = 3;
        nir_band_index = 4;
        swir1_index = 5;
    } else if (m_satelite_type == sad::TIME_ROW_SENTINEL_COMBINATION) {
        red_band_index = 3;
        nir_band_index = 7;  // B8
        swir1_index = 9;     // B11
    }

    QVector<sad::BANDS_FOR_CALCULATING_INDEXES> data_indexes;
    for (int i = 0; i < points.size(); ++i) {
        sad::BANDS_FOR_CALCULATING_INDEXES values;
        for (int j = 0; j < m_time_row[i].size(); ++j) {
            double value =
                m_time_row[i][j]
                    .data[((int)points[i].y() * m_time_row[i][j].width) +
                          (int)points[i].x()];
            double one_ksy_value = m_time_row[i][j].reflectance_mult * value +
                                   m_time_row[i][j].reflectance_add;

            if (m_satelite_type == sad::TIME_ROW_LANDSAT_COMBINATION) {
                one_ksy_value = m_time_row[i][j].reflectance_mult * value +
                                m_time_row[i][j].reflectance_add;
            } else if (m_satelite_type == sad::TIME_ROW_SENTINEL_COMBINATION) {
                one_ksy_value = value / 10000.0;
            }

            if (one_ksy_value == 0) continue;
            if (j == red_band_index) {
                values.RED_BAND = one_ksy_value;
            }
            if (j == nir_band_index) {
                values.NIR_BAND = one_ksy_value;
            }
            if (j == swir1_index) {
                values.SWIR1_BAND = one_ksy_value;
            }
        }
        data_indexes.push_back(values);
    }
    int common_size = data_indexes.size();
    QVector<double> ndvi_time_row(common_size);
    QVector<double> ndmi_time_row(common_size);
    for (int i = 0; i < common_size; ++i) {
        double ndvi = sam::calculateNDVI(data_indexes[i].NIR_BAND,
                                         data_indexes[i].RED_BAND);
        double ndmi = sam::calculateNDMI(data_indexes[i].NIR_BAND,
                                         data_indexes[i].SWIR1_BAND);
        ndvi_time_row[i] = ndvi;
        ndmi_time_row[i] = ndmi;
    }

    sad::NDMI_NDVI_TIME_ROW result;
    int dp_ndvi = 0;
    QVector<double> slopes;
    for (int i = ndvi_time_row.size() - 1; i > 0; --i) {
        QVector<double> time_frame =
            ndvi_time_row.mid(i - 1, ndvi_time_row.size() - i + 1);
        // std::reverse(time_frame.begin(), time_frame.end());
        // qDebug()<<"-------time frame-------";
        /*for(int j=0;j<time_frame.size();++j){
           qDebug()<<time_frame[j];
       }
       qDebug()<<"----end time frame----------";*/
        double slope = calculate_slope(time_frame);
        if (slope < 0) ++dp_ndvi;
        slopes.push_back(slope);
    }

    result.slopes = std::move(slopes);
    result.dp_ndvi = dp_ndvi;
    result.ndvi_time_row = std::move(ndvi_time_row);
    result.ndmi_time_row = std::move(ndmi_time_row);

    return result;
}

double MainWindowSatelliteComparator::calculate_slope(
    const QVector<double> &values) {
    LeastSquareSolver solver;
    double result = 0.0;
    std::vector<double> x_values(values.size());
    std::iota(x_values.begin(), x_values.end(), 1.0);
    solver.setModel(
        [](double x, const std::vector<double> &p) { return p[0] * x + p[1]; },
        2);
    solver.setData(x_values, values.toStdVector());
    solver.setInitialGuess({1.0, 1.0, 9.0});
    if (solver.solve()) {
        auto params = solver.getParameters();
        result = params[0];
        // qDebug() << "Slope:" << params[0] << "Intercept:" << params[1];
    }
    return result;
}

void MainWindowSatelliteComparator::setUpUi() {
    // Создаем спектральный виджет
    m_spectralWidget = new SpectralIndicesWidget();

    // Создаем док
    m_spectralDock = new QDockWidget("Спектральные индексы", this);
    m_spectralDock->setAllowedAreas(Qt::AllDockWidgetAreas);
    m_spectralDock->setFeatures(QDockWidget::DockWidgetMovable |
                                QDockWidget::DockWidgetFloatable);
    m_spectralDock->setWidget(m_spectralWidget);

    m_speyaDock = new QDockWidget("СПЭЯ", this);
    m_speyaDock->setAllowedAreas(Qt::RightDockWidgetArea);
    m_speyaDock->setFeatures(QDockWidget::DockWidgetMovable |
                             QDockWidget::DockWidgetFloatable);
    m_speyaDock->setWidget(m_speya_plot);
    m_speyaDock->setMinimumSize(QSize(400, 150));
    m_speya_plot->yAxis->setLabel("СПЭЯ Вт/(м²·мкм·ср)");
    m_speya_plot->xAxis->setLabel("Длина волны, нм");
    m_speya_plot->addGraph();

    m_acDock = new QDockWidget("Атмосферная коррекция");
    m_acDock->setAllowedAreas(Qt::RightDockWidgetArea);
    m_acDock->setFeatures(QDockWidget::DockWidgetMovable |
                          QDockWidget::DockWidgetFloatable);
    m_acDock->setWidget(&m_ac);

    // Добавляем доки в левую область
    addDockWidget(Qt::RightDockWidgetArea, m_spectralDock);
    addDockWidget(Qt::RightDockWidgetArea, m_speyaDock);
    addDockWidget(Qt::RightDockWidgetArea, m_acDock);

    setWindowTitle("Спектральный анализатор");
    resize(1200, 800);

    time_row_indexes_plot->setMinimumSize(QSize(400, 150));
    time_row_indexes_plot->setWindowTitle("Индексы NDVI, NDMI");
    time_row_indexes_plot->setInteractions(QCP::iRangeDrag | QCP::iRangeZoom |
                                           QCP::iSelectPlottables |
                                           QCP::iSelectLegend);
    time_row_indexes_plot->xAxis->setTickLabelRotation(90);
    time_row_indexes_plot->xAxis->setTickLabelPadding(8);
    time_row_indexes_plot->legend->setVisible(true);
    time_row_indexes_plot->yAxis->setLabel("Значение индексов");
    time_row_indexes_plot->xAxis->setLabel("Дата съёмки");
    time_row_indexes_plot->plotLayout()->setMargins(
        QMargins(0, 10, 50, 10));  // left, top, right, bottom
    time_row_indexes_plot->yAxis->setRange(-1, 1);
    m_time_row_spectralIndicesDock.setAllowedAreas(Qt::RightDockWidgetArea);
    m_time_row_spectralIndicesDock.setFeatures(
        QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetFloatable);
    m_time_row_spectralIndicesDock.setWidget(time_row_indexes_plot);
    m_time_row_spectralIndicesDock.setWindowTitle("Временной ряд индексов");
    addDockWidget(Qt::RightDockWidgetArea, &m_time_row_spectralIndicesDock);

    view_names_keys_and_docks.insert(
        "spectral_indicies",
        qMakePair(m_spectralDock, ui->action_spectral_indicies));
    view_names_keys_and_docks.insert(
        "index_time_series",
        qMakePair(&m_time_row_spectralIndicesDock, ui->actionTimeRowIndices));
    view_names_keys_and_docks.insert(
        "atmospheric_correction",
        qMakePair(m_acDock, ui->action_atm_correction));
    view_names_keys_and_docks.insert("speya",
                                     qMakePair(m_speyaDock, ui->action_speya));
}

void MainWindowSatelliteComparator::deleteTimeRowData() {
    if (m_time_row.empty()) return;
    for (int i = 0; i < m_time_row_qa_mask.size(); ++i) {
        if (m_time_row_qa_mask[i].data) {
            delete[] m_time_row_qa_mask[i].data;
            m_time_row_qa_mask[i].data = nullptr;
        }

        if (m_time_row_qa_mask[i].scl_data) {
            delete[] m_time_row_qa_mask[i].scl_data;
            m_time_row_qa_mask[i].scl_data = nullptr;
        }
    }
    m_time_row_sentinel_metadatas.clear();
    m_time_row.clear();
}

uint16_t *MainWindowSatelliteComparator::loadMaskForSentinel(
    int &width, int &height, const QString &rootPath) {
    qDebug() << rootPath;
    // Проверка: существует ли папка
    if (!QDir(rootPath).exists() || m_root_path.isEmpty()) {
        QMessageBox::warning(this, "Ошибка", "Папка не найдена: " + rootPath);
        return nullptr;
    }
    // MSK_CLDPRB_20m.jp2

    // QDesktopServices::openUrl(QUrl::fromLocalFile(m_root_path));
    QString pathToCloudMsk =
        satc::getPathToCloudMaskForSentinel(rootPath + "/manifest.safe");
    if (pathToCloudMsk.isEmpty()) {
        qDebug() << "файл маски не найден...";
        return nullptr;
    }
    qDebug() << "--->CLOUDMASK_FILE: " << pathToCloudMsk;

    pathToCloudMsk.replace(0, 1, rootPath);
    auto data = readTiff(pathToCloudMsk, width, height);
    qDebug() << "CLOUD MASK" << width << "--" << height;
    return data;
}

uint16_t *MainWindowSatelliteComparator::loadSCLForSentinel(
    int &width, int &height, const QString &rootPath) {
    width = 0;
    height = 0;

    QDirIterator it(rootPath, QStringList() << "*SCL_20m.jp2", QDir::Files,
                    QDirIterator::Subdirectories);

    QString sclPath;
    if (it.hasNext()) {
        sclPath = it.next();
    }

    if (sclPath.isEmpty()) {
        qDebug() << "SCL_20m.jp2 not found in:" << rootPath;
        return nullptr;
    }

    qDebug() << "SCL path:" << sclPath;
    return readTiff(sclPath, width, height);
}

uint16_t *MainWindowSatelliteComparator::loadSCLForSentinel_60m(
    int &width, int &height, const QString &rootPath) {
    width = 0;
    height = 0;

    QDirIterator it(rootPath, QStringList() << "*SCL_60m.jp2", QDir::Files,
                    QDirIterator::Subdirectories);

    QString sclPath;
    if (it.hasNext()) {
        sclPath = it.next();
    }

    if (sclPath.isEmpty()) {
        qDebug() << "SCL_60m.jp2 not found in:" << rootPath;
        return nullptr;
    }

    qDebug() << "SCL path:" << sclPath;
    return readTiff(sclPath, width, height);
}

bool MainWindowSatelliteComparator::saveSentinelToGeoTiff(
    const QVector<sad::BAND_DATA> &bands, const sad::geoTransform &gt,
    const QString &outputFilePath) {
    if (bands.isEmpty() || !bands[0].data) {
        qDebug() << "Error: No bands or data provided.";
        return false;
    }
    ProgressInformator pi(this, msg::kSaveBaseSentinelAs20mGeoTiff);
    // 1. Инициализация GDAL
    GDALAllRegister();
    GDALDriver *poDriver = GetGDALDriverManager()->GetDriverByName("GTiff");
    if (!poDriver) {
        qDebug() << "Error: GeoTIFF driver not found.";
        return false;
    }

    // 2. Подготовка опций создания (сжатие LZW для 16-битных данных)
    char **papszOptions = nullptr;
    papszOptions = CSLSetNameValue(papszOptions, "COMPRESS", "LZW");
    papszOptions = CSLSetNameValue(papszOptions, "TILED", "YES");
    papszOptions = CSLSetNameValue(papszOptions, "BIGTIFF", "IF_NEEDED");

    // 3. Создание набора данных (Dataset)
    // Берем размеры из первого канала
    int nXSize = bands[0].width;
    int nYSize = bands[0].height;
    int nBands = bands.size();

    GDALDataset *poDstDS =
        poDriver->Create(outputFilePath.toLocal8Bit().constData(), nXSize,
                         nYSize, nBands, GDT_UInt16, papszOptions);

    if (!poDstDS) {
        qDebug() << "Error: Could not create output file.";
        CSLDestroy(papszOptions);
        return false;
    }

    // 4. Установка ГЕОПРИВЯЗКИ (из вашей структуры)
    double adfGeoTransform[6];
    adfGeoTransform[0] = gt.ulX;
    adfGeoTransform[1] = gt.resX;
    adfGeoTransform[2] = gt.rotateX;
    adfGeoTransform[3] = gt.ulY;
    adfGeoTransform[4] = gt.rotateY;
    adfGeoTransform[5] = gt.resY;
    poDstDS->SetGeoTransform(adfGeoTransform);

    // 5. Установка ПРОЕКЦИИ (WGS84 UTM)
    OGRSpatialReference oSRS;
    // Предполагаем северное полушарие (1), так как это стандарт для
    // большинства данных Sentinel
    oSRS.SetUTM(static_cast<int>(gt.utmZone), 1);
    oSRS.SetWellKnownGeogCS("WGS84");

    char *pszWKT = nullptr;
    oSRS.exportToWkt(&pszWKT);
    poDstDS->SetProjection(pszWKT);
    CPLFree(pszWKT);

    // 6. ЗАПИСЬ ДАННЫХ
    for (int i = 0; i < nBands; ++i) {
        GDALRasterBand *poBand = poDstDS->GetRasterBand(i + 1);

        // Установка имени канала для удобства в QGIS/ArcGIS
        poBand->SetDescription(bands[i].gui_name.toLocal8Bit().constData());

        // Записываем массив целиком
        CPLErr err =
            poBand->RasterIO(GF_Write, 0, 0, nXSize, nYSize, bands[i].data,
                             nXSize, nYSize, GDT_UInt16, 0, 0);

        if (err != CE_None) {
            qDebug() << "Error writing band" << i + 1;
        }
    }

    // 7. Закрытие и очистка
    GDALClose(poDstDS);
    CSLDestroy(papszOptions);

    qDebug() << "File saved successfully:" << outputFilePath;
    return true;
}

void MainWindowSatelliteComparator::checkViewStatesExists() {
    QFileInfo fi("view_states.json");
    if (fi.exists()) return;
    saveViewStates();
}

void MainWindowSatelliteComparator::loadViewStates() {
    checkViewStatesExists();
    QJsonArray vs;
    jsn::getJsonArrayFromFile("view_states.json", vs);
    view_names_keys_and_docks.keys();
    for (int i = 0; i < vs.size(); ++i) {
        auto name = vs[i].toObject()["view_name"].toString();
        auto state = vs[i].toObject()["state"].toBool();
        view_names_keys_and_docks[name].second->setChecked(state);
        view_names_keys_and_docks[name].first->setVisible(state);
    }
}

void MainWindowSatelliteComparator::saveViewStates() {
    QStringList keys = view_names_keys_and_docks.keys();
    QJsonArray ja;
    for (int i = 0; i < keys.size(); ++i) {
        QJsonObject jo;
        jo["view_name"] = keys[i];
        jo["state"] = view_names_keys_and_docks[keys[i]].second->isChecked();
        ja.append(jo);
    }
    jsn::saveJsonArrayToFile("view_states.json", ja);
}

void MainWindowSatelliteComparator::restartApplication(const QString path,
                                                       int id) {
    // 1. Получаем путь к текущему исполняемому файлу
    QString program = QCoreApplication::applicationFilePath();

    // 2. Получаем исходные аргументы в правильной Юникод-кодировке
    QStringList arguments = QCoreApplication::arguments();

    // Удаляем первый аргумент (путь к самому файлу), если он есть
    if (!arguments.isEmpty()) {
        arguments.removeFirst();
    }

    arguments << "--file"
              << path;  // Передаем путь КАК ЕСТЬ, без ручных кавычек!
    arguments << "--context" << QString::number(id);

    // 4. Запускаем копию приложения.
    // QProcess сам корректно экранирует пробелы и кириллицу для Windows
    // API.
    QProcess::startDetached(program, arguments);

    // 5. Закрываем текущее приложение
    QCoreApplication::quit();
}

void MainWindowSatelliteComparator::handleRestartedApplication(
    const QString path, const int id) {
    // Надо добавить перечисления и обработать через Switch case
    if (id == 0) {  // Это перезагрузка для Sentinel с атмосферной коррекцией
        openSentinel2_l2a_HeaderData(path);
    } else if (id == 1) {  // Это перезагрузка для Sentinel без атмосферной
                           // коррекцией
        openSentinelTOA(path);
    } else if (id == 2) {  // Это перезагрузка для Landsat
        openCommonLandsatHeaderData(path);
    } else if (id == 3) {  // Временной ряд универсальный (Sentinel и Landsat)
        openTimeRowData();
    } else if (id == 4) {
        openSentinelTOA_60m(path);
    }
    qDebug() << "Handle Reloading ID:" << id;
}

void MainWindowSatelliteComparator::openSentinelTOA(QString headerName) {
    QFile file(headerName);
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "Не удалось открыть файл Sentinel XML";
        return;
    }

    QDomDocument doc;
    if (!doc.setContent(&file)) {
        qWarning() << "Ошибка разбора XML";
        file.close();
        return;
    }
    file.close();
    ui->graphicsView_satellite_image->setIsSignal(false);
    m_scene_cross_square_item->setVisible(false);
    m_sentinel_metadata.solar_irradiance =
        satc::extractSolarIrradianceForSentinel(headerName);
    const QString satelliteType =
        satc::extractSpacecraftName(headerName).toUpper();
    qDebug() << "Satellite name: " << satelliteType;
    m_satelite_type = sad::SENTINEL_2A;
    QString sentinelTOAname;
    if (satelliteType == satc::satellite_name_sentinel_2A) {
        m_satelite_type = sad::SENTINEL_2A;
        sentinelTOAname = satc::satellite_name_sentinel_2A_TOA;
        m_ac.updateSatelliteType("sentinel 2A");
    } else if (satelliteType == satc::satellite_name_sentinel_2B) {
        m_satelite_type = sad::SENTINEL_2B;
        sentinelTOAname = satc::satellite_name_sentinel_2B_TOA;
        m_ac.updateSatelliteType("sentinel 2B");
    } else if (satelliteType == satc::satellite_name_sentinel_2C) {
        m_satelite_type = sad::SENTINEL_2C;
        sentinelTOAname = satc::satellite_name_sentinel_2C_TOA;
        m_ac.updateSatelliteType("sentinel 2C");
    }
    title_satellite_name->setText(sentinelTOAname);
    ProgressInformator pi(this, msg::kLoadSentinel_Level_1_no_atm_correction);
    QFileInfo fi(headerName);
    m_root_path = fi.path();
    m_sentinel_metadata.root_path = fi.path();
    QString dataLoadingMessage = QString("Загрузка данных %1...")
                                     .arg(satc::satellite_name_sentinel_2A_TOA);
    ui->statusbar->showMessage(dataLoadingMessage);
    QApplication::processEvents();

    QStringList imageFiles;
    QDomNodeList imageNodes = doc.elementsByTagName("IMAGE_FILE");
    for (int i = 0; i < imageNodes.count(); ++i) {
        QDomNode node = imageNodes.at(i);
        imageFiles << node.toElement().text();
    }

    QStringList filteredFiles;

    for (const QString &file : qAsConst(imageFiles)) {
        for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
            // if (i != 1 && i != 2 && i != 3) continue;
            //  Ищем точное вхождение ключа как часть имени файла
            if (file.contains("_" + sad::sentinel_bands_keys[i])) {
                filteredFiles << file;
                break;  // нашли — переходим к следующему файлу
            }
        }
    }
    qDebug() << "filtered files:" << filteredFiles;

    for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
        QString target = "_" + sad::sentinel_bands_keys[i];
        QStringList list = filteredFiles.filter(target);
        if (list.size() == 1) {
            m_sentinel_metadata.sentinel_missed_channels[i] = false;
            m_sentinel_metadata.files[i] = list.at(0);
            qDebug() << m_sentinel_metadata.files[i];
        } else if (list.size() > 1) {
            qDebug() << "DUBLICATED FILES IN FINAL FILES LIST...";
        }
        target = "";
    }

    if (m_dynamic_checkboxes_widget) m_dynamic_checkboxes_widget->clear();
    QList<QString> availableBandNames;
    QString gui_channels[SENTINEL_BANDS_NUMBER];
    double central_waves[SENTINEL_BANDS_NUMBER];
    if (m_satelite_type == sad::SENTINEL_2A) {
        copyQStringArray(sad::sentinel_2A_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2A_central_wave_lengths,
                  sad::sentinel_2A_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    } else if (m_satelite_type == sad::SENTINEL_2B) {
        copyQStringArray(sad::sentinel_2B_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2B_central_wave_lengths,
                  sad::sentinel_2B_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    } else if (m_satelite_type == sad::SENTINEL_2C) {
        copyQStringArray(sad::sentinel_2C_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2C_central_wave_lengths,
                  sad::sentinel_2C_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    }

    for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
        if (!m_sentinel_metadata.sentinel_missed_channels[i]) {
            sad::BAND_DATA data;
            // if (gui_channels[i].contains("WV")) continue;
            availableBandNames << gui_channels[i];
            data.solar_irradiance = m_sentinel_metadata.solar_irradiance[i];
            data.gui_name = gui_channels[i];
            data.central_wave_length = central_waves[i];
            data.file_name = m_sentinel_metadata.files[i];
            data.resolution_in_pixel_meters =
                sad::sentinel_resolution_by_index[i];
            qDebug() << "file name: -->" << data.file_name;
            m_sentinel_data.append(data);
        }
    }
    m_dynamic_checkboxes_widget = new DynamicCheckboxWidget(
        availableBandNames, ui->verticalLayout_satellite_bands);
    m_dynamic_checkboxes_widget->setInitialCheckBoxesToggled({1, 2, 3});

    connect(m_dynamic_checkboxes_widget, SIGNAL(choosed_bands_changed()), this,
            SLOT(change_bands()));

    read_sentinel2_bands_data(m_sentinel_data, m_root_path);
    change_bands_and_show_image(m_sentinel_data);

    ui->statusbar->showMessage("");
    m_is_image_created = true;
    m_scene_cross_square_item->setVisible(true);
    ui->graphicsView_satellite_image->setIsSignal(true);
    QHash<QString, sad::geoTransform> sentinel_geo;
    if (filteredFiles.empty() == false) {
        QFileInfo finfo(m_root_path + "/" + filteredFiles[0] + ".jp2");
        QDir dir(finfo.absolutePath());
        dir.cdUp();
        const QString geo_file = dir.path() + "/MTD_TL.xml";
        fi.setFile(geo_file);
        auto xml_doc = fi.absoluteFilePath();
        qDebug() << xml_doc << "--->" << fi.exists();
        m_geo.utmZone = extractUTMZoneFromXML(xml_doc, m_geo);
        sentinel_geo = extractGeoPositions(xml_doc);
        m_geo.ulX = sentinel_geo["20"].ulX;
        m_geo.ulY = sentinel_geo["20"].ulY;
        m_geo.resX = 20;
        m_geo.resY = -20;

        QString date_time =
            getDateTimeFromXML(xml_doc).toString("yyyy/MM/dd hh:mm:ss");

        m_sentinel_metadata.image_attributes.date_acquired = date_time;
        auto dt = QDateTime::fromString(
            m_sentinel_metadata.image_attributes.date_acquired,
            "yyyy/MM/dd hh:mm:ss");
        if (isOffsetRequired(dt)) {
            SENTINEL_BASELINE_OFFSET = -1000;
        } else {
            SENTINEL_BASELINE_OFFSET = 0;
        }
        m_label_date_time->setText(date_time);
        // TODO CHECK AND WARN USER ABOUT WRONG VALUES AND ERRORS
        double sunZenitAngle = satc::getSunZenitAngleForSentinel(xml_doc);
        double sunAzimutAngle = satc::getSunAzimuthAngleForSentinel(xml_doc);
        double meanZenitCaptureAngle =
            satc::getAverageCaptureZenitAngle(xml_doc);
        double meanAzimutCaptureAngle =
            satc::getAverageCaptureAzimutAngle(xml_doc);
        m_ac.setSunZenitAngle(sunZenitAngle);
        m_ac.setSunAzimutAngle(sunAzimutAngle);
        m_ac.setCaptureZenitAngle(meanZenitCaptureAngle);
        m_ac.setCaptureAzimutAngle(meanAzimutCaptureAngle);
        m_sentinel_metadata.sunZenithAngle = sunZenitAngle;
        m_sentinel_metadata.sunAzimuthAngle = sunAzimutAngle;
        m_sentinel_metadata.cosSunZenithAngle =
            cos(M_PI / 180.0 * sunZenitAngle);
        qDebug() << "sza" << sunZenitAngle << "saa" << sunAzimutAngle
                 << "cosSun" << m_sentinel_metadata.cosSunZenithAngle;
    }
    auto x = m_sentinel_data[0].width / 2;
    auto y = m_sentinel_data[0].height / 2;
    samplePointOnSceneChangedEvent(QPointF(x, y));
    centerSceneOnCrossSquare();
    m_ac.setIsTOASentinelLoaded(true);
    isDataLoaded = true;
}

void MainWindowSatelliteComparator::loadMaskForSentinelMenu() {
    int width, height;
    uint16_t *raster = nullptr;
    if (m_root_path.isEmpty()) {
        uts::showNoDataAvailable();
        return;
    }
    raster = loadMaskForSentinel(width, height, m_root_path);

    qDebug() << "Cloud mask: " << width << " -- " << height;
    // Создаём QImage (Format_Grayscale8)
    QImage image(width, height, QImage::Format_Grayscale8);
    uchar *scanline = image.bits();
    int bytesPerLine = image.bytesPerLine();

    for (int y = 0; y < height; ++y) {
        uchar *line = scanline + y * bytesPerLine;
        const uint16_t *srcRow = raster + y * width;

        for (int x = 0; x < width; ++x) {
            uint16_t val = srcRow[x];
            if (val != 0) qDebug() << val;
            // Ограничиваем диапазон [0, 100]
            if (val > 100) {
                val = 100;
                qDebug() << "More Than 100";
            }

            // Конвертируем 0–100 → 0–255
            line[x] = static_cast<uchar>((val * 255) / 100);
        }
    }

    // Передаём создание виджета в GUI поток
    QMetaObject::invokeMethod(
        this,
        [image]() {
            QLabel *label = new QLabel;
            label->setPixmap(QPixmap::fromImage(image));
            label->setAttribute(Qt::WA_DeleteOnClose);
            label->setWindowTitle("Маска облаков");
            label->setScaledContents(true);
            QSize targetSize(800, 600);
            QSize scaledSize =
                image.size().scaled(targetSize, Qt::KeepAspectRatio);

            label->resize(scaledSize);
            label->show();
        },
        Qt::QueuedConnection);
}

void MainWindowSatelliteComparator::sendSpectrToMatlab() {
    if (!m_preview_plot || m_preview_plot->graphCount() <= 1) return;

    const QCPGraph *graph =
        m_preview_plot->graph(1);  // зафиксированный образец
    if (!graph || graph->dataCount() == 0) return;

    MatlabAppController matlabApp;
    if (!matlabApp.isRunning()) {
        matlabApp.runIfNotRunning();
        uts::showWarnigMessage(
            "Внимание!",
            "Spectra classifier не был запущен. Дождитесь окончания его "
            "загрузки и повторите отправку спектра.");
        return;
    }

    QVector<double> waves, spectr;
    waves.reserve(graph->dataCount());
    spectr.reserve(graph->dataCount());

    for (auto it = graph->data()->constBegin(); it != graph->data()->constEnd();
         ++it) {
        waves.append(it->key);
        spectr.append(it->value);
    }

    QString fullMatPath = QCoreApplication::applicationDirPath() + "/" +
                          matlabAppDirRelativeName + "/" + matFileName;

    MatFilesOperator mat;
    mat.saveSingleSpectrToMatFile(waves, spectr, fullMatPath);

    QJsonObject params;
    params["matFilePath"] = fullMatPath;
    m_rpc->call("processSingleSpectr", QJsonValue(params));
}

void MainWindowSatelliteComparator::loadSentinelTOA() {
    QString headerName =
        getPathToSentinelHeader(this, satc::satellite_name_sentinel_2A_TOA);
    if (isDataLoaded) {
        restartApplication(headerName, 1);
        return;
    }
    clearLandsat9DataBands();
    clear_satellite_data();
    clear_all_layers();
    deleteTimeRowData();
    openSentinelTOA(headerName);
}

void MainWindowSatelliteComparator::loadSentinelTOA_60m() {
    QString headerName =
        getPathToSentinelHeader(this, satc::satellite_name_sentinel_2A_TOA);
    if (isDataLoaded) {
        restartApplication(headerName, 4);
        return;
    }

    openSentinelTOA_60m(headerName);
}

void MainWindowSatelliteComparator::openSentinelTOA_60m(QString headerName) {
    qDebug() << "Sentinel TOA 60 metrov: " << headerName;
    QFile file(headerName);
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "Не удалось открыть файл Sentinel XML";
        return;
    }

    QDomDocument doc;
    if (!doc.setContent(&file)) {
        qWarning() << "Ошибка разбора XML";
        file.close();
        return;
    }
    file.close();
    ui->graphicsView_satellite_image->setIsSignal(false);
    m_scene_cross_square_item->setVisible(false);
    m_sentinel_metadata.solar_irradiance =
        satc::extractSolarIrradianceForSentinel(headerName);
    const QString satelliteType =
        satc::extractSpacecraftName(headerName).toUpper();
    qDebug() << "Satellite name: " << satelliteType;
    m_satelite_type = sad::SENTINEL_2A;
    QString sentinelTOAname;
    if (satelliteType == satc::satellite_name_sentinel_2A) {
        m_satelite_type = sad::SENTINEL_2A;
        sentinelTOAname = satc::satellite_name_sentinel_2A_TOA;
        m_ac.updateSatelliteType("sentinel 2A");
    } else if (satelliteType == satc::satellite_name_sentinel_2B) {
        m_satelite_type = sad::SENTINEL_2B;
        sentinelTOAname = satc::satellite_name_sentinel_2B_TOA;
        m_ac.updateSatelliteType("sentinel 2B");
    } else if (satelliteType == satc::satellite_name_sentinel_2C) {
        m_satelite_type = sad::SENTINEL_2C;
        sentinelTOAname = satc::satellite_name_sentinel_2C_TOA;
        m_ac.updateSatelliteType("sentinel 2C");
    }
    title_satellite_name->setText(sentinelTOAname);
    ProgressInformator pi(this, msg::kLoadSentinel_Level_1_no_atm_correction);
    QFileInfo fi(headerName);
    m_root_path = fi.path();
    m_sentinel_metadata.root_path = fi.path();
    QString dataLoadingMessage = QString("Загрузка данных %1...")
                                     .arg(satc::satellite_name_sentinel_2A_TOA);
    ui->statusbar->showMessage(dataLoadingMessage);
    QApplication::processEvents();

    QStringList imageFiles;
    QDomNodeList imageNodes = doc.elementsByTagName("IMAGE_FILE");
    for (int i = 0; i < imageNodes.count(); ++i) {
        QDomNode node = imageNodes.at(i);
        imageFiles << node.toElement().text();
    }

    QStringList filteredFiles;

    for (const QString &file : qAsConst(imageFiles)) {
        for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
            // if (i != 1 && i != 2 && i != 3) continue;
            //  Ищем точное вхождение ключа как часть имени файла
            if (file.contains("_" + sad::sentinel_bands_keys[i])) {
                filteredFiles << file;
                break;  // нашли — переходим к следующему файлу
            }
        }
    }
    qDebug() << "filtered files:" << filteredFiles;

    for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
        QString target = "_" + sad::sentinel_bands_keys[i];
        QStringList list = filteredFiles.filter(target);
        if (list.size() == 1) {
            m_sentinel_metadata.sentinel_missed_channels[i] = false;
            m_sentinel_metadata.files[i] = list.at(0);
            qDebug() << m_sentinel_metadata.files[i];
        } else if (list.size() > 1) {
            qDebug() << "DUBLICATED FILES IN FINAL FILES LIST...";
        }
        target = "";
    }

    if (m_dynamic_checkboxes_widget) m_dynamic_checkboxes_widget->clear();
    QList<QString> availableBandNames;
    QString gui_channels[SENTINEL_BANDS_NUMBER];
    double central_waves[SENTINEL_BANDS_NUMBER];
    if (m_satelite_type == sad::SENTINEL_2A) {
        copyQStringArray(sad::sentinel_2A_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2A_central_wave_lengths,
                  sad::sentinel_2A_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    } else if (m_satelite_type == sad::SENTINEL_2B) {
        copyQStringArray(sad::sentinel_2B_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2B_central_wave_lengths,
                  sad::sentinel_2B_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    } else if (m_satelite_type == sad::SENTINEL_2C) {
        copyQStringArray(sad::sentinel_2C_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2C_central_wave_lengths,
                  sad::sentinel_2C_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    }

    for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
        if (!m_sentinel_metadata.sentinel_missed_channels[i]) {
            sad::BAND_DATA data;
            // if (gui_channels[i].contains("WV")) continue;
            availableBandNames << gui_channels[i];
            data.solar_irradiance = m_sentinel_metadata.solar_irradiance[i];
            data.gui_name = gui_channels[i];
            data.central_wave_length = central_waves[i];
            data.file_name = m_sentinel_metadata.files[i];
            data.resolution_in_pixel_meters =
                sad::sentinel_resolution_by_index[i];
            qDebug() << "file name: -->" << data.file_name;
            m_sentinel_data.append(data);
        }
    }
    m_dynamic_checkboxes_widget = new DynamicCheckboxWidget(
        availableBandNames, ui->verticalLayout_satellite_bands);
    m_dynamic_checkboxes_widget->setInitialCheckBoxesToggled({1, 2, 3});

    connect(m_dynamic_checkboxes_widget, SIGNAL(choosed_bands_changed()), this,
            SLOT(change_bands()));

    read_sentinel2_bands_data_60m(m_sentinel_data, m_root_path);
    change_bands_and_show_image(m_sentinel_data);

    ui->statusbar->showMessage("");
    m_is_image_created = true;
    m_scene_cross_square_item->setVisible(true);
    ui->graphicsView_satellite_image->setIsSignal(true);
    QHash<QString, sad::geoTransform> sentinel_geo;
    if (filteredFiles.empty() == false) {
        QFileInfo finfo(m_root_path + "/" + filteredFiles[0] + ".jp2");
        QDir dir(finfo.absolutePath());
        dir.cdUp();
        const QString geo_file = dir.path() + "/MTD_TL.xml";
        fi.setFile(geo_file);
        auto xml_doc = fi.absoluteFilePath();
        qDebug() << xml_doc << "--->" << fi.exists();
        m_geo.utmZone = extractUTMZoneFromXML(xml_doc, m_geo);
        sentinel_geo = extractGeoPositions(xml_doc);
        m_geo.ulX = sentinel_geo["60"].ulX;
        m_geo.ulY = sentinel_geo["60"].ulY;
        m_geo.resX = 60;
        m_geo.resY = -60;

        QString date_time =
            getDateTimeFromXML(xml_doc).toString("yyyy/MM/dd hh:mm:ss");

        m_sentinel_metadata.image_attributes.date_acquired = date_time;
        auto dt = QDateTime::fromString(
            m_sentinel_metadata.image_attributes.date_acquired,
            "yyyy/MM/dd hh:mm:ss");
        if (isOffsetRequired(dt)) {
            SENTINEL_BASELINE_OFFSET = -1000;
        } else {
            SENTINEL_BASELINE_OFFSET = 0;
        }
        m_label_date_time->setText(date_time);
        // TODO CHECK AND WARN USER ABOUT WRONG VALUES AND ERRORS
        double sunZenitAngle = satc::getSunZenitAngleForSentinel(xml_doc);
        double sunAzimutAngle = satc::getSunAzimuthAngleForSentinel(xml_doc);
        double meanZenitCaptureAngle =
            satc::getAverageCaptureZenitAngle(xml_doc);
        double meanAzimutCaptureAngle =
            satc::getAverageCaptureAzimutAngle(xml_doc);
        m_ac.setSunZenitAngle(sunZenitAngle);
        m_ac.setSunAzimutAngle(sunAzimutAngle);
        m_ac.setCaptureZenitAngle(meanZenitCaptureAngle);
        m_ac.setCaptureAzimutAngle(meanAzimutCaptureAngle);
        m_sentinel_metadata.sunZenithAngle = sunZenitAngle;
        m_sentinel_metadata.sunAzimuthAngle = sunAzimutAngle;
        m_sentinel_metadata.cosSunZenithAngle =
            cos(M_PI / 180.0 * sunZenitAngle);
        qDebug() << "sza" << sunZenitAngle << "saa" << sunAzimutAngle
                 << "cosSun" << m_sentinel_metadata.cosSunZenithAngle;
    }
    auto x = m_sentinel_data[0].width / 2;
    auto y = m_sentinel_data[0].height / 2;
    samplePointOnSceneChangedEvent(QPointF(x, y));
    centerSceneOnCrossSquare();
    m_ac.setIsTOASentinelLoaded(true);
    m_ac.setIsResolution60m(true);
    isDataLoaded = true;
}

// подгрузка данных Sentinel c коррекцией sen2cor для сравнения
void MainWindowSatelliteComparator::loadSentinelSen2Cor() {
    QString headerName = getPathToSentinelHeader(this, "Sen2Cor");

    QFile file(headerName);
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "Не удалось открыть файл Sentinel XML";
        uts::showWarnigMessage("Файл не доступен для чтения",
                               "Проверьте путь к файлу и права доступа");
        return;
    }
    QDomDocument doc;
    if (!doc.setContent(&file)) {
        qWarning() << "Ошибка разбора XML";
        file.close();
        return;
    }
    file.close();
    m_sentinel_metadata_for_sen2cor.solar_irradiance =
        satc::extractSolarIrradianceForSentinel(headerName);
    const QString satelliteType =
        satc::extractSpacecraftName(headerName).toUpper();
    qDebug() << "Satellite name: " << satelliteType;
    sad::SATELLITE_TYPE satelite_type = sad::SENTINEL_2A;

    if (satelliteType == satc::satellite_name_sentinel_2A) {
        satelite_type = sad::SENTINEL_2A;
    } else if (satelliteType == satc::satellite_name_sentinel_2B) {
        satelite_type = sad::SENTINEL_2B;
    } else if (satelliteType == satc::satellite_name_sentinel_2C) {
        satelite_type = sad::SENTINEL_2C;
    }

    ProgressInformator progress_info(this, msg::kLoadSentinelWithAtmCorrection);

    QFileInfo fi(headerName);
    const QString root_path = fi.path();
    m_sentinel_metadata_for_sen2cor.root_path = fi.path();

    QStringList imageFiles;
    QDomNodeList imageNodes = doc.elementsByTagName("IMAGE_FILE");
    for (int i = 0; i < imageNodes.count(); ++i) {
        QDomNode node = imageNodes.at(i);
        imageFiles << node.toElement().text();
    }

    QStringList filteredFiles;

    for (const QString &file : qAsConst(imageFiles)) {
        for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
            // if (i != 1 && i != 2 && i != 3) continue;
            //  Ищем точное вхождение ключа как часть имени файла
            if (file.contains("_" + sad::sentinel_bands_keys[i])) {
                filteredFiles << file;
                break;  // нашли — переходим к следующему файлу
            }
        }
    }
    qDebug() << "filtered files:" << filteredFiles;

    QStringList finalFiles;
    QMap<QString, QString> bestResolutionForBand;
    const QStringList priorityOrder = {"R20m", "R10m", "R60m"};

    // Для каждого band ищем путь с наивысшим приоритетом по разрешению
    for (const QString &bandKey : sad::sentinel_bands_keys) {
        for (const QString &resolution : priorityOrder) {
            for (const QString &file : qAsConst(filteredFiles)) {
                if (file.contains(resolution) &&
                    file.contains("_" + bandKey + "_")) {
                    bestResolutionForBand[bandKey] = file;
                    break;  // нашли лучший — переходим к следующему band
                }
            }
            if (bestResolutionForBand.contains(bandKey))
                break;  // если уже найден — не ищем в меньших разрешениях
        }
    }

    // Собираем финальный список
    finalFiles = bestResolutionForBand.values();
    qDebug() << "final files: " << finalFiles;

    for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
        QString target = "_" + sad::sentinel_bands_keys[i] + "_";
        QStringList list = finalFiles.filter(target);
        if (list.size() == 1) {
            m_sentinel_metadata_for_sen2cor.sentinel_missed_channels[i] = false;
            m_sentinel_metadata_for_sen2cor.files[i] = list.at(0);
        } else if (list.size() > 1) {
            qDebug() << "DUBLICATED FILES IN FINAL FILES LIST...";
        }
        target = "";
    }

    QList<QString> availableBandNames;
    QString gui_channels[SENTINEL_BANDS_NUMBER];
    double central_waves[SENTINEL_BANDS_NUMBER];
    if (satelite_type == sad::SENTINEL_2A) {
        copyQStringArray(sad::sentinel_2A_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2A_central_wave_lengths,
                  sad::sentinel_2A_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    } else if (satelite_type == sad::SENTINEL_2B) {
        copyQStringArray(sad::sentinel_2B_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2B_central_wave_lengths,
                  sad::sentinel_2B_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    } else if (satelite_type == sad::SENTINEL_2C) {
        copyQStringArray(sad::sentinel_2C_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2C_central_wave_lengths,
                  sad::sentinel_2C_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    }

    for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
        if (!m_sentinel_metadata_for_sen2cor.sentinel_missed_channels[i]) {
            sad::BAND_DATA data;
            // if (gui_channels[i].contains("WV")) continue;
            availableBandNames << gui_channels[i];
            data.gui_name = gui_channels[i];
            data.solar_irradiance =
                m_sentinel_metadata_for_sen2cor.solar_irradiance[i];
            data.central_wave_length = central_waves[i];
            data.file_name = m_sentinel_metadata_for_sen2cor.files[i];

            bool isResolutionMissed = true;
            for (const QString &resolution : priorityOrder) {
                if (data.file_name.contains(resolution)) {
                    data.resolution_in_pixel_meters = resolution;
                    data.width =
                        sad::sentinel_resolutions.value(resolution).first;
                    data.height =
                        sad::sentinel_resolutions.value(resolution).second;
                    isResolutionMissed = false;
                    qDebug() << "r, w, h: " << data.resolution_in_pixel_meters
                             << data.width << data.height;
                    break;
                };
            }
            if (isResolutionMissed) {
                // TODO EXCEPTION
                // Мы обязательно должны знать разрешение
                //  Выбросить исключение
                qDebug() << "<--------------------- NO RESOLUTION EXCEPTION "
                            "!!!------------------>";
            }
            m_sen2cor_data.append(data);
        }
    }

    read_sentinel2_bands_data(m_sen2cor_data, root_path);

    QHash<QString, sad::geoTransform> sentinel_geo;
    if (filteredFiles.empty() == false) {
        QFileInfo finfo(root_path + "/" + filteredFiles[0] + ".jp2");
        QDir dir(finfo.absolutePath());
        dir.cdUp();
        dir.cdUp();
        const QString geo_file = dir.path() + "/MTD_TL.xml";
        fi.setFile(geo_file);
        auto xml_doc = fi.absoluteFilePath();
        qDebug() << xml_doc << "--->" << fi.exists();
        m_sen2cor_geo.utmZone = extractUTMZoneFromXML(xml_doc, m_sen2cor_geo);
        sentinel_geo = extractGeoPositions(xml_doc);
        m_sen2cor_geo.ulX = sentinel_geo["20"].ulX;
        m_sen2cor_geo.ulY = sentinel_geo["20"].ulY;
        m_sen2cor_geo.resX = 20;
        m_sen2cor_geo.resY = -20;

        QString date_time =
            getDateTimeFromXML(xml_doc).toString("yyyy/MM/dd hh:mm:ss");

        m_sentinel_metadata_for_sen2cor.image_attributes.date_acquired =
            date_time;
    }
    mask_for_sen2cor_data = loadSCLForSentinel(
        m_sen2cor_data[0].width, m_sen2cor_data[0].height, root_path);
    auto dt = QDateTime::fromString(
        m_sentinel_metadata_for_sen2cor.image_attributes.date_acquired,
        "yyyy/MM/dd hh:mm:ss");
    if (isOffsetRequired(dt)) {
        SENTINEL_BASELINE_Sen2Cor_OFFSET = -1000;
    } else {
        SENTINEL_BASELINE_Sen2Cor_OFFSET = 0;
    }
}

void MainWindowSatelliteComparator::loadSentinelSen2Cor_60m() {
    QString headerName = getPathToSentinelHeader(this, "Sen2Cor");

    QFile file(headerName);
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "Не удалось открыть файл Sentinel XML";
        uts::showWarnigMessage("Файл не доступен для чтения",
                               "Проверьте путь к файлу и права доступа");
        return;
    }
    QDomDocument doc;
    if (!doc.setContent(&file)) {
        qWarning() << "Ошибка разбора XML";
        file.close();
        return;
    }
    file.close();
    m_sentinel_metadata_for_sen2cor.solar_irradiance =
        satc::extractSolarIrradianceForSentinel(headerName);
    const QString satelliteType =
        satc::extractSpacecraftName(headerName).toUpper();
    qDebug() << "Satellite name: " << satelliteType;
    sad::SATELLITE_TYPE satelite_type = sad::SENTINEL_2A;

    if (satelliteType == satc::satellite_name_sentinel_2A) {
        satelite_type = sad::SENTINEL_2A;
    } else if (satelliteType == satc::satellite_name_sentinel_2B) {
        satelite_type = sad::SENTINEL_2B;
    } else if (satelliteType == satc::satellite_name_sentinel_2C) {
        satelite_type = sad::SENTINEL_2C;
    }

    ProgressInformator progress_info(this, msg::kLoadSentinelWithAtmCorrection);

    QFileInfo fi(headerName);
    const QString root_path = fi.path();
    m_sentinel_metadata_for_sen2cor.root_path = fi.path();

    QStringList imageFiles;
    QDomNodeList imageNodes = doc.elementsByTagName("IMAGE_FILE");
    for (int i = 0; i < imageNodes.count(); ++i) {
        QDomNode node = imageNodes.at(i);
        imageFiles << node.toElement().text();
    }

    QStringList filteredFiles;

    for (const QString &file : qAsConst(imageFiles)) {
        for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
            // if (i != 1 && i != 2 && i != 3) continue;
            //  Ищем точное вхождение ключа как часть имени файла
            if (file.contains("_" + sad::sentinel_bands_keys[i])) {
                filteredFiles << file;
                break;  // нашли — переходим к следующему файлу
            }
        }
    }
    qDebug() << "filtered files:" << filteredFiles;

    QStringList finalFiles;
    QMap<QString, QString> bestResolutionForBand;
    const QStringList priorityOrder = {"R20m", "R10m", "R60m"};

    // Для каждого band ищем путь с наивысшим приоритетом по разрешению
    for (const QString &bandKey : sad::sentinel_bands_keys) {
        for (const QString &resolution : priorityOrder) {
            for (const QString &file : qAsConst(filteredFiles)) {
                if (file.contains(resolution) &&
                    file.contains("_" + bandKey + "_")) {
                    bestResolutionForBand[bandKey] = file;
                    break;  // нашли лучший — переходим к следующему band
                }
            }
            if (bestResolutionForBand.contains(bandKey))
                break;  // если уже найден — не ищем в меньших разрешениях
        }
    }

    // Собираем финальный список
    finalFiles = bestResolutionForBand.values();
    qDebug() << "final files: " << finalFiles;

    for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
        QString target = "_" + sad::sentinel_bands_keys[i] + "_";
        QStringList list = finalFiles.filter(target);
        if (list.size() == 1) {
            m_sentinel_metadata_for_sen2cor.sentinel_missed_channels[i] = false;
            m_sentinel_metadata_for_sen2cor.files[i] = list.at(0);
        } else if (list.size() > 1) {
            qDebug() << "DUBLICATED FILES IN FINAL FILES LIST...";
        }
        target = "";
    }

    QList<QString> availableBandNames;
    QString gui_channels[SENTINEL_BANDS_NUMBER];
    double central_waves[SENTINEL_BANDS_NUMBER];
    if (satelite_type == sad::SENTINEL_2A) {
        copyQStringArray(sad::sentinel_2A_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2A_central_wave_lengths,
                  sad::sentinel_2A_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    } else if (satelite_type == sad::SENTINEL_2B) {
        copyQStringArray(sad::sentinel_2B_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2B_central_wave_lengths,
                  sad::sentinel_2B_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    } else if (satelite_type == sad::SENTINEL_2C) {
        copyQStringArray(sad::sentinel_2C_gui_band_names, gui_channels,
                         SENTINEL_BANDS_NUMBER);
        std::copy(sad::sentinel_2C_central_wave_lengths,
                  sad::sentinel_2C_central_wave_lengths + SENTINEL_BANDS_NUMBER,
                  central_waves);
    }

    for (int i = 0; i < SENTINEL_BANDS_NUMBER; ++i) {
        if (!m_sentinel_metadata_for_sen2cor.sentinel_missed_channels[i]) {
            sad::BAND_DATA data;
            // if (gui_channels[i].contains("WV")) continue;
            availableBandNames << gui_channels[i];
            data.gui_name = gui_channels[i];
            data.solar_irradiance =
                m_sentinel_metadata_for_sen2cor.solar_irradiance[i];
            data.central_wave_length = central_waves[i];
            data.file_name = m_sentinel_metadata_for_sen2cor.files[i];

            bool isResolutionMissed = true;
            for (const QString &resolution : priorityOrder) {
                if (data.file_name.contains(resolution)) {
                    data.resolution_in_pixel_meters = resolution;
                    data.width =
                        sad::sentinel_resolutions.value(resolution).first;
                    data.height =
                        sad::sentinel_resolutions.value(resolution).second;
                    isResolutionMissed = false;
                    qDebug() << "r, w, h: " << data.resolution_in_pixel_meters
                             << data.width << data.height;
                    break;
                };
            }
            if (isResolutionMissed) {
                // TODO EXCEPTION
                // Мы обязательно должны знать разрешение
                //  Выбросить исключение
                qDebug() << "<--------------------- NO RESOLUTION EXCEPTION "
                            "!!!------------------>";
            }
            m_sen2cor_data.append(data);
        }
    }

    read_sentinel2_bands_data_60m(m_sen2cor_data, root_path);

    QHash<QString, sad::geoTransform> sentinel_geo;
    if (filteredFiles.empty() == false) {
        QFileInfo finfo(root_path + "/" + filteredFiles[0] + ".jp2");
        QDir dir(finfo.absolutePath());
        dir.cdUp();
        dir.cdUp();
        const QString geo_file = dir.path() + "/MTD_TL.xml";
        fi.setFile(geo_file);
        auto xml_doc = fi.absoluteFilePath();
        qDebug() << xml_doc << "--->" << fi.exists();
        m_sen2cor_geo.utmZone = extractUTMZoneFromXML(xml_doc, m_sen2cor_geo);
        sentinel_geo = extractGeoPositions(xml_doc);
        m_sen2cor_geo.ulX = sentinel_geo["60"].ulX;
        m_sen2cor_geo.ulY = sentinel_geo["60"].ulY;
        m_sen2cor_geo.resX = 60;
        m_sen2cor_geo.resY = -60;

        QString date_time =
            getDateTimeFromXML(xml_doc).toString("yyyy/MM/dd hh:mm:ss");

        m_sentinel_metadata_for_sen2cor.image_attributes.date_acquired =
            date_time;
    }
    mask_for_sen2cor_data = loadSCLForSentinel_60m(
        m_sen2cor_data[0].width, m_sen2cor_data[0].height, root_path);
    auto dt = QDateTime::fromString(
        m_sentinel_metadata_for_sen2cor.image_attributes.date_acquired,
        "yyyy/MM/dd hh:mm:ss");
    if (isOffsetRequired(dt)) {
        SENTINEL_BASELINE_Sen2Cor_OFFSET = -1000;
    } else {
        SENTINEL_BASELINE_Sen2Cor_OFFSET = 0;
    }
}

void MainWindowSatelliteComparator::setCursorByGeo() {
    GeoPointFinder *gpf = new GeoPointFinder;
    gpf->setAttribute(Qt::WA_DeleteOnClose);
    gpf->show();
    connect(gpf, &GeoPointFinder::setGeoCoordinatesAsSample, this,
            [this](QPointF latLon) {
                sad::geoTransform geo;
                if (m_satelite_type != sad::TIME_ROW_LANDSAT_COMBINATION &&
                    m_satelite_type != sad::TIME_ROW_SENTINEL_COMBINATION) {
                    geo = m_geo;
                } else {
                    geo = m_time_row_geo[0];
                }
                QPointF pixel = geoToPixel(latLon.x(), latLon.y(), geo);
                if (pixel.x() < 0 && pixel.y() < 0)
                    return;  // конвертация не удалась
                samplePointOnSceneChangedEvent(pixel);
                centerSceneOnCrossSquare();
            });
}

void MainWindowSatelliteComparator::setExternalSampleFromClipboard() {
    // Очищаем векторы перед записью новых данных
    QVector<double> waves;
    QVector<double> values;

    // 1. Забираем текст из системного буфера обмена
    QClipboard *clipboard = QApplication::clipboard();
    QString clipboardText = clipboard->text();

    if (clipboardText.isEmpty()) {
        qWarning() << "Буфер обмена пуст!";
        uts::showWarnigMessage("Внешний образец не установлен!",
                               "Буфер обмена пуст.");
        return;
    }

    QTextStream stream(&clipboardText, QIODevice::ReadOnly);

    QLocale cLocale(QLocale::C);
    bool okWave = false;
    bool okVal = false;

    // Регулярное выражение для разделения по любым пробелам/табуляциям
    QRegularExpression spacesOrTabs("\\s+");

    // 5. Читаем оставшиеся строки с данными
    while (!stream.atEnd()) {
        QString line = stream.readLine().trimmed();
        if (line.isEmpty()) continue;  // Пропускаем пустые строки

        // Разбиваем строку на элементы
        QStringList tokens = line.split(spacesOrTabs);

        // Проверяем, что в строке есть как минимум два значения
        if (tokens.size() >= 2) {
            double wave = cLocale.toDouble(tokens.at(0), &okWave);
            double val = cLocale.toDouble(tokens.at(1), &okVal);

            // Если оба числа успешно распарсились, добавляем их в
            // соответствующие векторы
            if (okWave && okVal) {
                waves.append(wave);
                values.append(val);
            } else {
                qWarning() << "Не удалось распознать числа в строке:" << line;
            }
        }
    }
    if (waves.empty() || values.empty() || waves.size() != values.size()) {
        uts::showWarnigMessage("Ошибка разбора данных",
                               "Внешний спектр не установлен");
        return;
    }
    qDebug() << "Считано точек:" << waves.size();
    m_is_bekas = true;
    auto sat_waves = getWaves();
    bool isNeedToFold = true;
    int true_counter = 0;
    if (sat_waves.size() >= waves.size()) {
        for (int i = 0; i < waves.size(); ++i) {
            if (sat_waves[i] == waves[i] &&
                (values[i] <= 1 && values[i] >= 0)) {
                ++true_counter;
            }
        }
    }
    if (true_counter == waves.size()) {
        isNeedToFold = false;
        m_bekas_sample = values;
    }
    if (isNeedToFold) {
        processBekasDataForComparing(waves, values);
    }
    QString bekas_sample = "//EXTERNAL FOLDED SPECTR\n";

    for (int i = 0; i < m_bekas_sample.size(); ++i) {
        bekas_sample.append(QString::number(sat_waves[i]));
        bekas_sample.append("\t");
        bekas_sample.append(QString::number(m_bekas_sample[i]));
        bekas_sample.append("\n");
    }
    su::openInNotepad(bekas_sample);
}

void MainWindowSatelliteComparator::onStretchParamsChanged() {
    double lowPct = ui->widget_image_saturation_light_corrector->getLowPct();
    double highPct = ui->widget_image_saturation_light_corrector->getHighPct();
    double gamma = ui->widget_image_saturation_light_corrector->getGamma();

    // --- Обновление основного снимка ---
    if (m_current_r) {
        QImage imgNew = buildRgbPercentile(
            m_current_r, m_current_g, m_current_b, m_current_w, m_current_h,
            m_current_mask, lowPct, highPct, gamma);
        if (!imgNew.isNull()) {
            m_satellite_image = imgNew;
            ui->widget_image_saturation_light_corrector
                ->setDefaultSatLightValues();
            auto pixmap = QPixmap::fromImage(m_satellite_image);
            m_scene->removeItem(m_image_item);
            delete m_image_item;
            m_image_item = new QGraphicsPixmapItem(pixmap);
            m_image_item->setCursor(Qt::CrossCursor);
            m_image_item->setZValue(Z_INDEX_BASE_IMAGE);
            m_scene->addItem(m_image_item);
            m_scene->update();
        }
    }

    // --- Обновление снимков временного ряда ---
    if (!m_viewers.empty() && !m_time_row.empty()) {
        auto imgs = get_cropedImages_for_time_row(m_time_row, m_satelite_type);
        for (int i = 0; i < imgs.size() && i < m_viewers.size(); ++i) {
            m_viewers[i]->setImage(QPixmap::fromImage(imgs[i]));
        }
    }
}

void MainWindowSatelliteComparator::createImageWithAtmCorrecton() {
    if (m_sentinel_data.empty()) {
        qDebug() << "Create Image with Atm correction Failed.....Because "
                    "sentinel data EMPTY";
        uts::showNoDataAvailable();
        return;
    }
    auto sd = m_sentinel_data[0];
    const int width = sd.width;
    const int height = sd.height;
    const int startX = 0;
    const int startY = 0;

    QImage img(width, height, QImage::Format_RGB32);
    QVector<double> speya;
    speya.resize(10);

    for (int i = 0; i < height; ++i) {
        const int globalY = startY + i;
        QRgb *scanline = reinterpret_cast<QRgb *>(img.scanLine(i));

        for (int j = 0; j < width; ++j) {
            const int globalX = startX + j;

            QVector<double> rawValues =
                getSentinelSpeyaValues(globalX, globalY);

            for (int k = 0; k < 10; ++k) {
                speya[k] = rawValues[k];
            }
            auto result = m_ac.getAlbedoBySpeya(speya);

            int r = qBound(0, static_cast<int>(result[1] * 255), 255);
            int g = qBound(0, static_cast<int>(result[2] * 255), 255);
            int b = qBound(0, static_cast<int>(result[3] * 255), 255);

            scanline[j] = qRgb(r, g, b);
        }
    }

    QString filePath = QDir::tempPath() + "/sentinel_output.png";
    if (img.save(filePath)) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(filePath));
    }
}

void MainWindowSatelliteComparator::calculateSen2CorCATIaccuracy() {
    qDebug() << "Total sentinel data size:" << m_sentinel_data.size();
    qDebug() << "Total sen2cor data size:" << m_sen2cor_data.size();
    if (m_sen2cor_data.size() < 10 || m_sentinel_data.size() < 10) {
        qDebug() << "Size is less than required";
        uts::showNoDataAvailable();
        return;
    }

    const int width = m_sentinel_data[0].width;
    const int height = m_sentinel_data[0].height;
    qDebug() << "Dimensions:" << width << "x" << height;

    const quint64 total_pixels = static_cast<quint64>(width) * height;
    qDebug() << "Total pixels number:" << total_pixels;

    const int progress_step_y = qMax(1, height / 100);

    if (!mask_for_sen2cor_data) {
        qDebug() << "Error: mask_for_sen2cor_data is null!";
        return;
    }
    ProgressInformator progress_info(this,
                                     msg::kCalculateSen2Cor_vs_CATI_metrics);
    QString full_report;
    full_report.reserve(50000);
    QTextStream report_stream(&full_report);
    report_stream << "=== SATELLITE COMPARATOR REPORT ===\n\n";

    QJsonObject json_root;
    json_root["width"] = width;
    json_root["height"] = height;
    json_root["total_pixels"] = static_cast<qint64>(total_pixels);
    QJsonArray json_variants_array;

    // Матрица фильтрации: добавили Dark area pixels 6-й строкой и 5-м
    // столбцом
    bool variants[6][5] = {
        {true, true, true, true, true},  // General (включает все 5 классов)
        {true, false, false, false, false},  // Vegetated
        {false, true, false, false, false},  // Not vegetated
        {false, false, true, false, false},  // Water
        {false, false, false, true, false},  // Unclassified
        {false, false, false, false, true}   // Dark area pixels
    };

    for (int var = 0; var < 6; ++var) {
        quint32 vegetation_counter = 0;
        quint32 not_vegetation_counter = 0;
        quint32 water_counter = 0;
        quint32 unclassified_counter = 0;
        quint32 dark_area_counter = 0;
        quint32 general_counter = 0;
        quint32 skipped_counter = 0;

        double general_RMSEs[10] = {0.0};
        double general_MAEs[10] = {0.0};
        double general_SMAPEs[10] = {0.0};
        double general_Biases[10] = {0.0};
        double sum_X[10] = {0.0};
        double sum_X2[10] = {0.0};

        QElapsedTimer timer;
        timer.start();

        for (int y = 0; y < height; ++y) {
            if (y % progress_step_y == 0 || y == height - 1) {
                int percentage = (y * 100) / height;
                const int bar_width = 20;
                int progress = (y * bar_width) / height;

                std::string bar = "[";
                for (int i = 0; i < bar_width; ++i) {
                    if (i < progress)
                        bar += "=";
                    else if (i == progress)
                        bar += ">";
                    else
                        bar += " ";
                }
                bar += "]";

                std::cerr << "\r" << bar << " " << percentage << "% "
                          << "(Row " << y << "/" << height << ") "
                          << "| Elapsed: " << timer.elapsed() << " ms   "
                          << std::flush;
            }

            const quint64 row_offset = static_cast<quint64>(y) * width;

            for (int x = 0; x < width; ++x) {
                const quint64 current_pixel_index = row_offset + x;
                const auto class_value =
                    mask_for_sen2cor_data[current_pixel_index];

                // Проверка классов SCL Sentinel-2
                if (class_value == 4) {
                    ++vegetation_counter;
                    if (!variants[var][0]) continue;
                } else if (class_value == 5) {
                    ++not_vegetation_counter;
                    if (!variants[var][1]) continue;
                } else if (class_value == 6) {
                    ++water_counter;
                    if (!variants[var][2]) continue;
                } else if (class_value == 7) {
                    ++unclassified_counter;
                    if (!variants[var][3]) continue;
                } else if (class_value == 2) {  // Класс Dark area pixels
                    ++dark_area_counter;
                    if (!variants[var][4]) continue;
                } else {
                    ++skipped_counter;
                    continue;
                }

                ++general_counter;

                const auto speya = getSentinelSpeyaValues(x, y);
                const auto sen2cor_ksy = getSen2CorKsy(x, y);
                QVector<double> cati;
                if (var == 0) {
                    cati = m_ac.calculateAlbedo(speya, 0);
                } else {
                    cati = m_ac.calculateAlbedo(speya, class_value);
                }

                if (cati.size() < 10) continue;

                for (int i = 0; i < 10; ++i) {
                    const double actual = sen2cor_ksy[i];
                    const double forecast = cati[i];
                    const double dif = actual - forecast;
                    const double abs_dif = std::abs(dif);

                    general_RMSEs[i] += dif * dif;
                    general_MAEs[i] += abs_dif;

                    const double denominator =
                        (std::abs(actual) + std::abs(forecast)) / 2.0;
                    if (denominator > 1e-9) {
                        general_SMAPEs[i] += (abs_dif / denominator);
                    }

                    sum_X[i] += actual;
                    sum_X2[i] += actual * actual;
                    general_Biases[i] += (forecast - actual);
                }
            }
        }
        std::cerr << std::endl;

        QString processing_variant;
        if (var == 0) processing_variant = "General";
        if (var == 1) processing_variant = "Vegetated";
        if (var == 2) processing_variant = "Not vegetated";
        if (var == 3) processing_variant = "Water";
        if (var == 4) processing_variant = "Unclassified";
        if (var == 5) processing_variant = "Dark area pixels";

        const qint64 total_elapsed_ms = timer.elapsed();

        double general_d =
            general_counter > 0 ? static_cast<double>(general_counter) : 1.0;
        double total_d =
            total_pixels > 0 ? static_cast<double>(total_pixels) : 1.0;

        auto logAndAppend = [&](const QString &line) {
            qDebug().noquote() << line;
            report_stream << line << "\n";
        };

        QJsonObject json_variant;
        json_variant["variant"] = processing_variant;
        json_variant["execution_time_ms"] = total_elapsed_ms;
        json_variant["processed_pixels"] = static_cast<qint64>(general_counter);

        logAndAppend(
            "\n============================================================"
            "===="
            "======================");
        logAndAppend("  VARIANT SUMMARY: " + processing_variant.toUpper());
        logAndAppend(
            "=============================================================="
            "===="
            "====================");
        logAndAppend(QString("  Execution Time : %1 ms (%2 sec)")
                         .arg(total_elapsed_ms)
                         .arg(total_elapsed_ms / 1000.0, 0, 'f', 2));
        logAndAppend(QString("  Processed Pixels: %1 / %2")
                         .arg(general_counter)
                         .arg(total_pixels));
        logAndAppend(
            "--------------------------------------------------------------"
            "----"
            "--------------------");
        logAndAppend("  Pixel Distribution Breakdown:");

        QJsonObject json_distribution;
        bool is_veg_target = variants[var][0];
        bool is_not_veg_target = variants[var][1];
        bool is_water_target = variants[var][2];
        bool is_unclassified_target = variants[var][3];
        bool is_dark_area_target = variants[var][4];

        if (is_veg_target && vegetation_counter > 0) {
            double pct = (vegetation_counter / general_d) * 100.0;
            logAndAppend(QString("    Vegetation     : %1 (%2%)")
                             .arg(vegetation_counter)
                             .arg(pct, 0, 'f', 2));
            json_distribution["vegetation"] =
                QJsonObject{{"count", static_cast<qint64>(vegetation_counter)},
                            {"percentage", pct}};
        }
        if (is_not_veg_target && not_vegetation_counter > 0) {
            double pct = (not_vegetation_counter / general_d) * 100.0;
            logAndAppend(QString("    Not Vegetation: %1 (%2%)")
                             .arg(not_vegetation_counter)
                             .arg(pct, 0, 'f', 2));
            json_distribution["not_vegetation"] = QJsonObject{
                {"count", static_cast<qint64>(not_vegetation_counter)},
                {"percentage", pct}};
        }
        if (is_water_target && water_counter > 0) {
            double pct = (water_counter / general_d) * 100.0;
            logAndAppend(QString("    Water          : %1 (%2%)")
                             .arg(water_counter)
                             .arg(pct, 0, 'f', 2));
            json_distribution["water"] =
                QJsonObject{{"count", static_cast<qint64>(water_counter)},
                            {"percentage", pct}};
        }
        if (is_unclassified_target && unclassified_counter > 0) {
            double pct = (unclassified_counter / general_d) * 100.0;
            logAndAppend(QString("    Unclassified   : %1 (%2%)")
                             .arg(unclassified_counter)
                             .arg(pct, 0, 'f', 2));
            json_distribution["unclassified"] = QJsonObject{
                {"count", static_cast<qint64>(unclassified_counter)},
                {"percentage", pct}};
        }
        if (is_dark_area_target && dark_area_counter > 0) {
            double pct = (dark_area_counter / general_d) * 100.0;
            logAndAppend(QString("    Dark area pixels: %1 (%2%)")
                             .arg(dark_area_counter)
                             .arg(pct, 0, 'f', 2));
            json_distribution["dark_area_pixels"] =
                QJsonObject{{"count", static_cast<qint64>(dark_area_counter)},
                            {"percentage", pct}};
        }

        if (var == 0 && skipped_counter > 0) {
            double pct = (skipped_counter / total_d) * 100.0;
            logAndAppend(QString("    Skipped        : %1 (%2% of total image)")
                             .arg(skipped_counter)
                             .arg(pct, 0, 'f', 2));
            json_distribution["skipped"] =
                QJsonObject{{"count", static_cast<qint64>(skipped_counter)},
                            {"percentage_of_total", pct}};
        }
        json_variant["pixel_distribution"] = json_distribution;

        if (general_counter == 0) {
            logAndAppend(
                "  Warning: No pixels were processed for metrics "
                "calculation.");
            logAndAppend(
                "=========================================================="
                "===="
                "========================\n");
            json_variant["channels"] = QJsonArray();
            json_variants_array.append(json_variant);
            continue;
        }

        logAndAppend(
            "--------------------------------------------------------------"
            "----"
            "--------------------");
        logAndAppend("  Accuracy Metrics per Channel:");
        logAndAppend(QString("%1 | %2 | %3 | %4 | %5 | %6 | %7")
                         .arg("Channel", -10)
                         .arg("RMSE", -10)
                         .arg("NRMSE (%)", -11)
                         .arg("MAE", -10)
                         .arg("SMAPE (%)", -11)
                         .arg("R2 Score", -11)
                         .arg("Bias", -10));
        logAndAppend(
            "-----------+------------+-------------+------------+----------"
            "---+"
            "-------------+----------");

        const double prefix = 1.0 / general_counter;
        const double n = static_cast<double>(general_counter);
        QJsonArray json_channels_array;

        for (int i = 0; i < 10; ++i) {
            const double rmse = std::sqrt(prefix * general_RMSEs[i]);

            const double mean_actual = sum_X[i] * prefix;
            const double nrmse = (std::abs(mean_actual) > 1e-9)
                                     ? ((rmse / mean_actual) * 100.0)
                                     : 0.0;

            const double mae = prefix * general_MAEs[i];
            const double smape = (prefix * general_SMAPEs[i]) * 100.0;
            const double bias = prefix * general_Biases[i];

            const double total_sum_squares =
                sum_X2[i] - ((sum_X[i] * sum_X[i]) / n);
            double r2_value =
                (total_sum_squares > 1e-9)
                    ? (1.0 - (general_RMSEs[i] / total_sum_squares))
                    : 0.0;

            logAndAppend(QString("Ch %1 | %2 | %3 | %4 | %5 | %6 | %7")
                             .arg(QString("#%1").arg(i + 1), -8)
                             .arg(rmse, -10, 'f', 5)
                             .arg(nrmse, -11, 'f', 3)
                             .arg(mae, -10, 'f', 5)
                             .arg(smape, -11, 'f', 3)
                             .arg(r2_value, -11, 'f', 4)
                             .arg(bias, -10, 'f', 5));

            QJsonObject json_channel;
            json_channel["channel"] = i + 1;
            json_channel["rmse"] = rmse;
            json_channel["nrmse_percent"] = nrmse;
            json_channel["mae"] = mae;
            json_channel["smape_percent"] = smape;
            json_channel["r2_score"] = r2_value;
            json_channel["bias"] = bias;
            json_channels_array.append(json_channel);
        }

        json_variant["channels"] = json_channels_array;
        json_variants_array.append(json_variant);

        logAndAppend(
            "=============================================================="
            "===="
            "====================\n");
    }  // Конец цикла по var

    report_stream.flush();
    su::openInNotepad(full_report);

    json_root["variants"] = json_variants_array;
    QJsonDocument json_doc(json_root);
    QString json_report =
        QString::fromUtf8(json_doc.toJson(QJsonDocument::Indented));
    su::openInNotepad(json_report);
}

void MainWindowSatelliteComparator::basePixelAnalyzer() {
    qDebug() << "................. BASE PIXEL ANALYZER ...............";
    qDebug() << "Total sentinel data size:" << m_sentinel_data.size();
    if (m_sentinel_data.size() < 10) {
        uts::showNoDataAvailable();
        return;
    }
    ProgressInformator pi(this, msg::kFindBasePixelAsMoreLinear);
    const int width = m_sentinel_data[0].width;
    const int height = m_sentinel_data[0].height;

    // Структура/переменные для хранения лучшего результата
    int bestX = -1;
    int bestY = -1;
    double minSseError = std::numeric_limits<double>::max();
    QVector<double>
        bestSpeya;  // Предполагаем, что getSentinelSpeyaValues возвращает
                    // QVector<double> или аналогичный контейнер

    // Лямбда для расчета ошибки аппроксимации прямой (МНК)
    auto calculateLinearError = [](const auto &vector10) -> double {
        const int n = 10;  // Размер строго 10 по условию

        double sumX = 0.0, sumY = 0.0, sumXY = 0.0, sumX2 = 0.0;
        for (int i = 0; i < n; ++i) {
            double x = i;
            double y = static_cast<double>(vector10[i]);

            sumX += x;
            sumY += y;
            sumXY += x * y;
            sumX2 += x * x;
        }

        double denominator = n * sumX2 - sumX * sumX;

        // Если знаменатель 0 (что математически невозможно для X от 0 до 9,
        // но для безопасности оставим)
        if (qFuzzyIsNull(denominator))
            return std::numeric_limits<double>::max();

        // Коэффициенты прямой y = m*x + c
        double m = (n * sumXY - sumX * sumY) / denominator;
        double c = (sumY - m * sumX) / n;

        // Считаем сумму квадратов остатков (SSE)
        double sse = 0.0;
        for (int i = 0; i < n; ++i) {
            double x = i;
            double predictedY = m * x + c;
            double residual = static_cast<double>(vector10[i]) - predictedY;
            sse += residual * residual;
        }

        return sse;
    };

    // Основной цикл обхода изображения
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const auto speya = getSentinelKsyValues(x, y);

            // Защита: если вектор вернулся пустым или поврежденным
            if (speya.size() < 10) continue;
            bool isNegative = false;
            for (int i = 0; i < speya.size(); ++i) {
                if (speya[i] < 0) {
                    isNegative = true;
                    break;
                }
            }
            if (isNegative) continue;

            // Считаем ошибку для текущего пикселя
            double currentError = calculateLinearError(speya);

            // Ищем глобальный минимум
            if (currentError < minSseError) {
                minSseError = currentError;
                bestX = x;
                bestY = y;
                // Сохраняем вектор (может потребоваться явное приведение
                // типов в зависимости от getSentinelSpeyaValues)
                bestSpeya.resize(10);
                std::copy_n(speya.begin(), 10, bestSpeya.begin());
            }
        }
    }

    // Вывод результатов анализа
    if (bestX != -1) {
        qDebug() << "=== Best Linear Vector Found ===";
        qDebug() << "Coordinates X:" << bestX << "Y:" << bestY;
        qDebug() << "Minimal SSE Error:" << minSseError;

        QString vectorStr = "Values: [";
        for (double v : bestSpeya) vectorStr += QString::number(v) + " ";
        vectorStr += "]";
        qDebug().noquote() << vectorStr;
        samplePointOnSceneChangedEvent(QPointF(bestX, bestY));

    } else {
        qDebug() << "No valid vectors were processed.";
    }
}

void MainWindowSatelliteComparator::save_cati_as_geotiff(const QString id) {
    qDebug() << "Check Geo tiff info...." << id;
    auto polItem =
        ui->graphicsView_satellite_image->getPolygonById(id)->boundingRect();
    // createImageWithAtmCorrecton()
}

void MainWindowSatelliteComparator::saveCATIasGeoTiff() {
    qDebug() << "Check SAVE ALL IMAGE CATI TO Geo tiff";
    if (m_sentinel_data.empty()) {
        uts::showNoDataAvailable();
        return;
    }
    if (!m_ac.getIsBasePixelChoosedAndProcessed()) {
        uts::showInfoMessage(
            "Базовый пиксель не расчитан.",
            "Выберите базовый пиксель и нажмите кнопку расчитать.");
        return;
    };

    int width = m_sentinel_data[0].width;
    int height = m_sentinel_data[0].height;
    qDebug() << "CATI size: " << width * height;
    ProgressInformator pi(this, msg::kSaveCATIasGeoTiff);
    QVector<sad::BAND_DATA> temp_cati(10);
    qDebug() << "TempCati size: " << temp_cati.size();
    for (int i = 0; i < 10; ++i) {
        temp_cati[i].resolution_in_pixel_meters =
            m_sentinel_data[i].resolution_in_pixel_meters;
        temp_cati[i].gui_name = m_sentinel_data[i].gui_name;
        temp_cati[i].width = width;
        temp_cati[i].height = height;
        temp_cati[i].data = new uint16_t[width * height]{};
    }
    for (int i = 0; i < height; ++i) {
        for (int j = 0; j < width; ++j) {
            auto speya = getSentinelSpeyaValues(j, i);
            auto ksy_value = m_ac.calculateAlbedo(speya);  //*10000 +1000
            for (int k = 0; k < 10; ++k) {
                double value = ksy_value[k] * 10000 + 1000;
                uint16_t uvalue = static_cast<uint16_t>(value);
                temp_cati[k].data[(i * width) + j] = uvalue;
            }
        }
    }
    QString dtS;
    if (m_label_date_time) {
        dtS = m_label_date_time->text();
    }
    QDateTime dt = QDateTime::fromString(dtS, "yyyy/MM/dd hh:mm:ss");
    dtS = dt.toString("yyyyMMdd_hhmmss");
    saveSentinelToGeoTiff(temp_cati, m_geo, dtS + "_cati.tiff");
    for (int i = 0; i < temp_cati.size(); ++i) {
        delete[] temp_cati[i].data;
        temp_cati[i].data = nullptr;
    }
}

void MainWindowSatelliteComparator::showRgbImage(const uint16_t *r,
                                                 const uint16_t *g,
                                                 const uint16_t *b, int width,
                                                 int height, double lowPct,
                                                 double highPct, double gamma,
                                                 const uint16_t *cloudMask) {
    // ProgressInformator progress_info(this, satc::message_changing_bands);

    // Сохраняем сырые указатели для возможного пересчёта при изменении
    // параметров
    m_current_r = r;
    m_current_g = g;
    m_current_b = b;
    m_current_w = width;
    m_current_h = height;
    m_current_mask = cloudMask;

    QImage imgNew = buildRgbPercentile(r, g, b, width, height, cloudMask,
                                       lowPct, highPct, gamma);

    if (imgNew.isNull()) return;

    if (m_image_item) {
        m_scene->removeItem(m_image_item);
        delete m_image_item;
    }
    m_satellite_image = imgNew;
    auto pixmap = QPixmap::fromImage(m_satellite_image);
    m_image_item = new QGraphicsPixmapItem(pixmap);
    m_image_item->setCursor(Qt::CrossCursor);
    m_image_item->setZValue(Z_INDEX_BASE_IMAGE);
    m_scene->addItem(m_image_item);
    m_scene->setSceneRect(pixmap.rect());
    ui->graphicsView_satellite_image->centerOn(m_image_item);
    updateImage();
}

void MainWindowSatelliteComparator::create_index_dynamic_maps(
    const QString &roiId) {
    if (m_time_row.empty()) return;

    const int N = m_time_row.size();
    if (m_time_row_dates_unix_time.first.size() != N) {
        qWarning() << "Нет временных меток для временного ряда";
        return;
    }

    const QString ndviLayerId = "TIME_GRADIENT_NDVI_" + roiId;
    const QString ndmiLayerId = "TIME_GRADIENT_NDMI_" + roiId;
    const QString summaryLayerId = "TIME_GRADIENT_AGREGATION_" + roiId;

    // Удаляем предыдущие результаты для этого ROI
    for (const QString &key : {ndviLayerId, ndmiLayerId, summaryLayerId}) {
        if (m_layers_search_result_items.contains(key)) {
            m_layer_gui_list->removeItemList(key);
        }
    }

    QVector<double> julianDays(N);
    const qint64 t0 = m_time_row_dates_unix_time.first[0];
    for (int i = 0; i < N; ++i) {
        julianDays[i] =
            static_cast<double>(m_time_row_dates_unix_time.first[i] - t0) /
            86400.0;
    }

    int xSize = INT_MAX;
    int ySize = INT_MAX;
    for (int i = 0; i < N; ++i) {
        xSize = qMin(xSize, m_time_row[i][0].width);
        ySize = qMin(ySize, m_time_row[i][0].height);
    }

    auto roi_item = ui->graphicsView_satellite_image->getPolygonById(roiId);
    if (!roi_item) return;

    QPolygonF polygon = roi_item->mapToScene(roi_item->polygon());
    QRectF bbox = roi_item->mapToScene(roi_item->boundingRect()).boundingRect();

    QVector<QPointF> insidePoints;
    for (int x = static_cast<int>(bbox.left());
         x <= static_cast<int>(bbox.right()); ++x) {
        for (int y = static_cast<int>(bbox.top());
             y <= static_cast<int>(bbox.bottom()); ++y) {
            if (polygon.containsPoint(QPointF(x, y), Qt::OddEvenFill)) {
                insidePoints.append(QPointF(x, y));
            }
        }
    }

    if (insidePoints.isEmpty()) return;
    qDebug() << "=-=-=-=-=-=-=-";
    GradientMaskResult ndviMask =
        buildGradientClassMap(insidePoints, julianDays, xSize, ySize, 0);
    GradientMaskResult ndmiMask =
        buildGradientClassMap(insidePoints, julianDays, xSize, ySize, 1);

    if (!ndviMask.isValid() && !ndmiMask.isValid()) {
        qWarning() << "Не удалось построить ни NDVI, ни NDMI маску";
        return;
    }

    GradientMaskResult summaryMask =
        buildCombinedGradientClassMap(ndviMask, ndmiMask);

    if (ndviMask.isValid()) {
        if (auto *item = buildGradientMaskItem(ndviMask)) {
            m_scene->addItem(item);
            m_layers_search_result_items.insert(ndviLayerId, item);
            m_layer_gui_list->addItemToList(ndviLayerId,
                                            buildIndexDynamicsLegendTooltip(),
                                            QColor(34, 139, 34), Qt::Unchecked);
            m_layer_legends.insert(ndviLayerId, buildDpGradientLegend());
        }
    }

    if (ndmiMask.isValid()) {
        if (auto *item = buildGradientMaskItem(ndmiMask)) {
            m_scene->addItem(item);
            m_layers_search_result_items.insert(ndmiLayerId, item);
            m_layer_gui_list->addItemToList(
                ndmiLayerId, buildIndexDynamicsLegendTooltip(),
                QColor(30, 144, 255), Qt::Unchecked);
            m_layer_legends.insert(ndmiLayerId, buildDpGradientLegend());
        }
    }

    if (summaryMask.isValid()) {
        if (auto *item = buildGradientMaskItem(summaryMask)) {
            m_scene->addItem(item);
            m_layers_search_result_items.insert(summaryLayerId, item);
            m_layer_gui_list->addItemToList(summaryLayerId,
                                            buildIndexDynamicsLegendTooltip(),
                                            QColor(200, 200, 30));
            m_layer_legends.insert(summaryLayerId, buildDpGradientLegend());
        }
    }
}

GradientMaskResult MainWindowSatelliteComparator::buildGradientClassMap(
    const QVector<QPointF> &insidePoints, const QVector<double> &julianDays,
    int xSize, int ySize, int indexType) {
    GradientMaskResult result;
    result.xSize = xSize;
    result.ySize = ySize;
    result.classes.fill(-1, xSize * ySize);
    result.gradients.fill(std::numeric_limits<double>::quiet_NaN(),
                          xSize * ySize);
    result.r2.fill(0.0, xSize * ySize);

    const int N = m_time_row.size();
    const bool is_landsat =
        (m_satelite_type == sad::TIME_ROW_LANDSAT_COMBINATION);

    const int red_band = 3;
    const int nir_band = is_landsat ? 4 : 7;
    const int swir_band = is_landsat ? 5 : 9;

    for (const QPointF &pt : insidePoints) {
        int px = static_cast<int>(pt.x());
        int py = static_cast<int>(pt.y());
        if (px < 0 || px >= xSize || py < 0 || py >= ySize) continue;

        double latitude = 0.0, longitude = 0.0;
        getGeoCoordinates(px, py, m_time_row_geo[0], latitude, longitude,
                          false);

        QVector<QPointF> pts(N);
        pts[0] = QPointF(px, py);

        bool anyBad = false;
        for (int i = 1; i < N; ++i) {
            pts[i] = geoToPixel(latitude, longitude, m_time_row_geo[i]);
            int bx = static_cast<int>(pts[i].x());
            int by = static_cast<int>(pts[i].y());
            if (bx < 0 || bx >= xSize || by < 0 || by >= ySize) {
                anyBad = true;
                break;
            }
        }
        if (anyBad) continue;

        if (!isDataCloudShadow_OK(pts)) {
            continue;
        }

        QVector<double> indexSeries;
        QVector<double> xValid;

        for (int i = 0; i < N; ++i) {
            int bx = static_cast<int>(pts[i].x());
            int by = static_cast<int>(pts[i].y());

            auto getValue = [&](int bandIdx) -> double {
                auto &bd = m_time_row[i][bandIdx];
                uint16_t raw = bd.data[by * bd.width + bx];
                return is_landsat
                           ? (bd.reflectance_mult * raw + bd.reflectance_add)
                           : (raw / 10000.0);
            };

            double red = getValue(red_band);
            double nir = getValue(nir_band);
            double swir = getValue(swir_band);

            if (red <= 0 || nir <= 0 || swir <= 0) continue;
            if (red > 1 || nir > 1 || swir > 1) continue;

            double val = (indexType == 0) ? sam::calculateNDVI(nir, red)
                                          : sam::calculateNDMI(nir, swir);

            indexSeries.push_back(val);
            xValid.push_back(julianDays[i]);
        }

        if (xValid.size() < minNumInTimerowForGradient) continue;

        auto fit = fitLinear(xValid, indexSeries);
        if (!fit.valid) continue;

        int dpClass = (indexType == 0) ? classifyByNdviGradient(fit.G, fit.R2)
                                       : classifyByNdmiGradient(fit.G, fit.R2);

        if (dpClass < 0) continue;

        const int idx = py * xSize + px;
        result.classes[idx] = dpClass;
        result.gradients[idx] = fit.G;
        result.r2[idx] = fit.R2;
    }

    return result;
}

GradientMaskResult MainWindowSatelliteComparator::buildCombinedGradientClassMap(
    const GradientMaskResult &ndviMask, const GradientMaskResult &ndmiMask) {
    GradientMaskResult result;
    if (!ndviMask.isValid() && !ndmiMask.isValid()) {
        return result;
    }

    const GradientMaskResult *base = ndviMask.isValid() ? &ndviMask : &ndmiMask;
    result.xSize = base->xSize;
    result.ySize = base->ySize;
    result.classes.fill(-1, result.xSize * result.ySize);
    result.gradients.fill(std::numeric_limits<double>::quiet_NaN(),
                          result.xSize * result.ySize);
    result.r2.fill(0.0, result.xSize * result.ySize);

    for (int i = 0; i < result.classes.size(); ++i) {
        const int cNdvi = ndviMask.isValid() ? ndviMask.classes[i] : -1;
        const int cNdmi = ndmiMask.isValid() ? ndmiMask.classes[i] : -1;

        const double gNdvi = ndviMask.isValid() ? ndviMask.gradients[i] : 0.0;
        const double gNdmi = ndmiMask.isValid() ? ndmiMask.gradients[i] : 0.0;

        const double r2Ndvi = ndviMask.isValid() ? ndviMask.r2[i] : 0.0;
        const double r2Ndmi = ndmiMask.isValid() ? ndmiMask.r2[i] : 0.0;

        const int combinedClass =
            combineGradientClasses(cNdvi, gNdvi, r2Ndvi, cNdmi, gNdmi, r2Ndmi);

        result.classes[i] = combinedClass;

        // дозополняем поля структуры на основе данных с NDVI и NDMI
        if (combinedClass >= 0) {
            if (cNdvi >= 0 && cNdmi >= 0) {
                result.gradients[i] = 0.5 * (gNdvi + gNdmi);
                result.r2[i] = qMax(r2Ndvi, r2Ndmi);
            } else if (cNdvi >= 0) {
                result.gradients[i] = gNdvi;
                result.r2[i] = r2Ndvi;
            } else if (cNdmi >= 0) {
                result.gradients[i] = gNdmi;
                result.r2[i] = r2Ndmi;
            }
        }
    }

    return result;
}

QGraphicsPixmapItem *MainWindowSatelliteComparator::buildGradientMaskItem(
    const GradientMaskResult &mask, const QColor &layerColorHint) {
    Q_UNUSED(layerColorHint);

    if (!mask.isValid()) return nullptr;

    auto *new_layer = new uchar[mask.xSize * mask.ySize * 4];
    std::memset(new_layer, 0, mask.xSize * mask.ySize * 4);

    bool hasAnyPixel = false;

    for (int y = 0; y < mask.ySize; ++y) {
        for (int x = 0; x < mask.xSize; ++x) {
            const int cls = mask.classes[y * mask.xSize + x];
            if (cls < 0) continue;

            QColor color = dpClassColor(cls);
            const int offset = (y * mask.xSize + x) * 4;
            new_layer[offset] = color.red();
            new_layer[offset + 1] = color.green();
            new_layer[offset + 2] = color.blue();
            new_layer[offset + 3] = 255;
            hasAnyPixel = true;
        }
    }

    if (!hasAnyPixel) {
        delete[] new_layer;
        return nullptr;
    }

    auto cleanup = [](void *info) { delete[] static_cast<uchar *>(info); };
    QImage img(new_layer, mask.xSize, mask.ySize, mask.xSize * 4,
               QImage::Format_RGBA8888, cleanup, new_layer);

    auto *item = new QGraphicsPixmapItem(QPixmap::fromImage(img));
    item->setZValue(ui->graphicsView_satellite_image->getMaxZValue(m_scene));
    return item;
}

void MainWindowSatelliteComparator::
    on_action_load_hyper_spectral_data_triggered() {
    const QString SignaturaPath = QDir(QCoreApplication::applicationDirPath())
                                      .filePath("hypercube/BadForest.exe");

    QDesktopServices::openUrl(QUrl::fromLocalFile(SignaturaPath));
}

void MainWindowSatelliteComparator::export_roi_indexes_dynamics(
    const QString &roiId) {
    auto showError = [this](const QString &message) {
        QMessageBox::warning(this, tr("Динамика индексов"), message);
    };

    if (m_time_row.isEmpty()) {
        showError(tr("Сначала загрузите временной ряд."));
        return;
    }

    const int dateCount = m_time_row.size();

    if (m_time_row_geo.size() != dateCount ||
        m_time_row_qa_mask.size() != dateCount ||
        m_time_row_dates_unix_time.second.size() != dateCount) {
        showError(
            tr("Количество снимков, геопривязок, масок "
               "и подписей дат не совпадает."));
        return;
    }

    const bool isLandsat = m_satelite_type == sad::TIME_ROW_LANDSAT_COMBINATION;

    const bool isSentinel =
        m_satelite_type == sad::TIME_ROW_SENTINEL_COMBINATION;

    if (!isLandsat && !isSentinel) {
        showError(
            tr("Открытые данные не являются поддерживаемым временным рядом."));
        return;
    }

    const int redIndex = 3;
    const int nirIndex = isLandsat ? 4 : 7;
    const int swirIndex = isLandsat ? 5 : 9;
    const int maxBandIndex = std::max(redIndex, std::max(nirIndex, swirIndex));

    auto *roiItem = ui->graphicsView_satellite_image->getPolygonById(roiId);

    if (!roiItem) {
        showError(tr("Область интереса не найдена."));
        return;
    }

    // Существующие функции используют координаты каналов и масок
    // в одной пиксельной сетке. Здесь явно проверяем это условие.
    for (int i = 0; i < dateCount; ++i) {
        const auto &bands = m_time_row[i];

        if (bands.size() <= maxBandIndex) {
            showError(
                tr("Снимок №%1: отсутствуют необходимые каналы.").arg(i + 1));
            return;
        }

        const int width = bands[0].width;
        const int height = bands[0].height;

        if (width <= 0 || height <= 0) {
            showError(
                tr("Снимок №%1: некорректный размер изображения.").arg(i + 1));
            return;
        }

        for (int bandIndex : {redIndex, nirIndex, swirIndex}) {
            const auto &band = bands[bandIndex];

            if (!band.data || band.width != width || band.height != height) {
                showError(tr("Снимок №%1: необходимые каналы не загружены "
                             "или имеют разные размеры.\n"
                             "Расчёт требует каналов в общей пиксельной сетке.")
                              .arg(i + 1));
                return;
            }
        }

        const auto &qa = m_time_row_qa_mask[i];

        if (!qa.data || qa.width != width || qa.height != height) {
            showError(tr("Снимок №%1: маска качества отсутствует "
                         "или её размер отличается от размера каналов.")
                          .arg(i + 1));
            return;
        }

        if (isSentinel && (!qa.scl_data || qa.scl_width != width ||
                           qa.scl_height != height)) {
            showError(tr("Снимок №%1: маска SCL отсутствует "
                         "или её размер отличается от размера каналов.")
                          .arg(i + 1));
            return;
        }
    }

    const QPolygonF polygon = roiItem->mapToScene(roiItem->polygon());

    if (polygon.isEmpty()) {
        showError(tr("Полигон области интереса пуст."));
        return;
    }

    const QRectF bounds = polygon.boundingRect();

    if (!std::isfinite(bounds.left()) || !std::isfinite(bounds.right()) ||
        !std::isfinite(bounds.top()) || !std::isfinite(bounds.bottom())) {
        showError(tr("Полигон содержит некорректные координаты."));
        return;
    }

    const int baseWidth = m_time_row[0][0].width;
    const int baseHeight = m_time_row[0][0].height;

    const double clippedLeft = std::max(0.0, bounds.left());

    const double clippedRight =
        std::min(static_cast<double>(baseWidth - 1), bounds.right());

    const double clippedTop = std::max(0.0, bounds.top());

    const double clippedBottom =
        std::min(static_cast<double>(baseHeight - 1), bounds.bottom());

    if (clippedLeft > clippedRight || clippedTop > clippedBottom) {
        showError(tr("Область интереса находится за пределами изображения."));
        return;
    }

    const int left = static_cast<int>(std::ceil(clippedLeft));
    const int right = static_cast<int>(std::floor(clippedRight));
    const int top = static_cast<int>(std::ceil(clippedTop));
    const int bottom = static_cast<int>(std::floor(clippedBottom));

    QVector<double> sumNdvi(dateCount, 0.0);
    QVector<double> sumNdmi(dateCount, 0.0);

    QVector<double> pixelNdvi(dateCount);
    QVector<double> pixelNdmi(dateCount);
    QVector<QPointF> points(dateCount);

    quint64 roiPixelCount = 0;
    quint64 acceptedPixelCount = 0;

    // Такая же трактовка координат пикселей, как в существующем
    // calculate_time_row_gradient(): проверяются точки (x, y).
    for (int y = top; y <= bottom; ++y) {
        for (int x = left; x <= right; ++x) {
            const QPointF scenePoint(x, y);

            if (!polygon.containsPoint(scenePoint, Qt::OddEvenFill)) {
                continue;
            }

            ++roiPixelCount;

            double latitude = 0.0;
            double longitude = 0.0;

            getGeoCoordinates(x, y, m_time_row_geo[0], latitude, longitude,
                              false);

            if (!std::isfinite(latitude) || !std::isfinite(longitude)) {
                continue;
            }

            points[0] = scenePoint;

            bool valid = true;

            for (int i = 1; i < dateCount; ++i) {
                points[i] = geoToPixel(latitude, longitude, m_time_row_geo[i]);

                const double px = points[i].x();
                const double py = points[i].y();

                const int width = m_time_row[i][0].width;
                const int height = m_time_row[i][0].height;

                if (!std::isfinite(px) || !std::isfinite(py) || px < 0.0 ||
                    py < 0.0 || px >= width || py >= height) {
                    valid = false;
                    break;
                }
            }

            if (!valid) {
                continue;
            }

            // Отбрасывает пиксель целиком, если хотя бы на одной
            // дате есть облако, тень или неподходящая маска.
            if (!isDataCloudShadow_OK(points)) {
                continue;
            }

            // Проверяем значения индексов на ВСЕХ датах.
            // Пока ничего не добавляем к общим суммам.
            for (int i = 0; i < dateCount; ++i) {
                const int px = static_cast<int>(points[i].x());
                const int py = static_cast<int>(points[i].y());

                const auto &bands = m_time_row[i];

                if (isSentinel) {
                    const auto &qa = m_time_row_qa_mask[i];

                    const qint64 sclOffset =
                        static_cast<qint64>(py) * qa.scl_width + px;

                    const uint16_t scl = qa.scl_data[sclOffset];

                    // Дополнение к существующей проверке:
                    // исключаем NoData и дефектные пиксели SCL.
                    if (scl == 0 || scl == 1) {
                        valid = false;
                        break;
                    }
                }

                auto readReflectance = [&](int bandIndex,
                                           double &result) -> bool {
                    const auto &band = bands[bandIndex];

                    const qint64 offset =
                        static_cast<qint64>(py) * band.width + px;

                    const uint16_t raw = band.data[offset];

                    // Для текущих uint16_t-данных считаем
                    // исходное значение 0 отсутствующими данными.
                    if (raw == 0) {
                        return false;
                    }

                    if (isLandsat) {
                        result =
                            band.reflectance_mult * raw + band.reflectance_add;
                    } else {
                        // Как в существующем getIndexesForTimeRow().
                        int OFFSET =
                            m_time_row_sentinel_metadatas[i].BASE_LINE_OFFSET;
                        result = (raw + OFFSET) / 10000.0;
                    }

                    return std::isfinite(result);
                };

                double red = 0.0;
                double nir = 0.0;
                double swir = 0.0;

                if (!readReflectance(redIndex, red) ||
                    !readReflectance(nirIndex, nir) ||
                    !readReflectance(swirIndex, swir)) {
                    valid = false;
                    break;
                }

                if (std::abs(nir + red) < 1e-12 ||
                    std::abs(nir + swir) < 1e-12) {
                    valid = false;
                    break;
                }
                pixelNdvi[i] = sam::calculateNDVI(nir, red);
                pixelNdmi[i] = sam::calculateNDMI(nir, swir);
                if (!std::isfinite(pixelNdvi[i]) ||
                    !std::isfinite(pixelNdmi[i])) {
                    valid = false;
                    break;
                }
            }

            if (!valid) {
                continue;
            }

            // Пиксель пригоден на всех датах — принимаем весь ряд.
            for (int i = 0; i < dateCount; ++i) {
                sumNdvi[i] += pixelNdvi[i];
                sumNdmi[i] += pixelNdmi[i];
            }

            ++acceptedPixelCount;
        }
    }

    if (roiPixelCount == 0) {
        showError(tr("Внутри области интереса нет пикселей изображения."));
        return;
    }

    if (acceptedPixelCount == 0) {
        showError(
            tr("В выбранной ROI нет пикселей, пригодных на всех датах.\n"
               "Проверяются облака, тени, NoData и корректность обоих "
               "индексов."));
        return;
    }

    QString text;
    QTextStream out(&text);

    out << "Index time series for ROI\n";
    out << "ROI: " << roiId << "\n";
    out << "Number of dates: " << dateCount << "\n";

    out << "ROI pixels within the reference image: " << roiPixelCount << "\n";

    out << "Accepted pixels: " << acceptedPixelCount << "\n";

    out << "Rejected pixels: " << (roiPixelCount - acceptedPixelCount) << "\n";

    out << "The same set of pixels is used for all dates.\n";

    out << "A pixel is rejected for the entire time series "
           "if it is invalid on any date.\n\n";

    out << "Date\tNDVI_mean\tNDMI_mean\tN\n";

    const double count = static_cast<double>(acceptedPixelCount);

    for (int i = 0; i < dateCount; ++i) {
        const double meanNdvi = sumNdvi[i] / count;
        const double meanNdmi = sumNdmi[i] / count;

        out << m_time_row_dates_unix_time.second[i] << "\t"
            << QString::number(meanNdvi, 'f', 6) << "\t"
            << QString::number(meanNdmi, 'f', 6) << "\t" << acceptedPixelCount
            << "\n";
    }

    out.flush();

    su::openInNotepad(text);

    // Формируем данные для Дэвиса.
    // По X — количество дней от первой даты временного ряда.
    std::vector<double> plotX;
    std::vector<double> plotNdvi;
    std::vector<double> plotNdmi;

    plotX.reserve(dateCount);
    plotNdvi.reserve(dateCount);
    plotNdmi.reserve(dateCount);

    auto parseDate = [](const QString &value) -> QDate {
        const QString dateText = value.trimmed();

        QDate date = QDate::fromString(dateText, "yyyy_MM_dd");

        if (!date.isValid()) {
            date = QDate::fromString(dateText, "yyyy-MM-dd");
        }

        return date;
    };

    const QDate firstDate = parseDate(m_time_row_dates_unix_time.second[0]);

    if (!firstDate.isValid()) {
        showError(
            tr("Текстовый результат сформирован, "
               "но не удалось распознать первую дату для графика."));
        return;
    }

    for (int i = 0; i < dateCount; ++i) {
        const QDate date = parseDate(m_time_row_dates_unix_time.second[i]);

        if (!date.isValid()) {
            showError(tr("Текстовый результат сформирован, "
                         "но не удалось распознать дату: %1")
                          .arg(m_time_row_dates_unix_time.second[i]));
            return;
        }

        plotX.push_back(static_cast<double>(firstDate.daysTo(date)));

        plotNdvi.push_back(sumNdvi[i] / count);
        plotNdmi.push_back(sumNdmi[i] / count);
    }

    dv::Config config;

    config.chart.title = QString("ROI: %1 | NDVI / NDMI | N = %2")
                             .arg(roiId)
                             .arg(static_cast<qulonglong>(acceptedPixelCount))
                             .toUtf8()
                             .toStdString();

    config.chart.xLabel = QString("Days since %1")
                              .arg(firstDate.toString("yyyy-MM-dd"))
                              .toStdString();

    config.chart.yLabel = "Mean index";
    config.chart.isFitPlotToWindow = true;

    dv::holdOn();

    dv::show(plotX, plotNdvi, "NDVI");
    dv::show(plotX, plotNdmi, "NDMI");

    dv::holdOff(config);
}

namespace {

constexpr int kRoiClassificationIndexCount = 6;

using RoiIndexValues = std::array<double, kRoiClassificationIndexCount>;

const std::array<QString, kRoiClassificationIndexCount>
    kRoiClassificationIndexNames = {
        {QString::fromLatin1(sam::kSpectralIndexNDVI),
         QString::fromLatin1(sam::kSpectralIndexNDMI),
         QString::fromLatin1(sam::kSpectralIndexDSWI),
         QString::fromLatin1(sam::kSpectralIndexEVI),
         QString::fromLatin1(sam::kSpectralIndexNBR),
         QString::fromLatin1(sam::kSpectralIndexNDSWIR)}};

RoiIndexValues calculateRoiClassificationIndices(
    const sam::BandIndicesValues &bands) {
    return {
        {sam::calculateNDVI(bands.nir1, bands.red),

         sam::calculateNDMI(bands.nir1, bands.swir2),

         sam::calculateDSWI(bands.nir1, bands.green, bands.swir2, bands.red),

         sam::calculateEVI(bands.nir1, bands.red, bands.blue),

         sam::calculateNBR(bands.nir2, bands.swir3),

         sam::calculateNDSWIR(bands.nir2, bands.swir2)}};
}

bool hasUsableRoiClassificationSpectrum(const QVector<double> &waves,
                                        const QVector<double> &values) {
    if (waves.isEmpty() || waves.size() != values.size()) {
        return false;
    }

    // Полностью нулевой спектр рассматриваем как отсутствие данных.
    bool hasNonZeroFiniteValue = false;

    for (double value : values) {
        if (std::isfinite(value) && value != 0.0) {
            hasNonZeroFiniteValue = true;
            break;
        }
    }

    return hasNonZeroFiniteValue;
}

QVector<QRgb> buildRoiClassificationColorTable(const PlantHealth &classifier) {
    // 0 — прозрачный фон; 1..6 — классы PlantHealth.
    QVector<QRgb> colors(256, qRgba(0, 0, 0, 0));

    for (int healthClass = 1; healthClass <= 6; ++healthClass) {
        const QColor color(
            QString::fromStdString(classifier.getClassColor(healthClass)));

        colors[healthClass] = color.rgba();
    }

    return colors;
}

GeoTiffClassLegend buildRoiClassificationLegend(const PlantHealth &classifier) {
    GeoTiffClassLegend legend;

    for (int healthClass = 1; healthClass <= 6; ++healthClass) {
        const QColor color(
            QString::fromStdString(classifier.getClassColor(healthClass)));

        const QString name =
            QString::fromUtf8(sam::kHealthClassesRussian[healthClass - 1]);

        legend.append({color, name});
    }

    return legend;
}

QString buildRoiClassificationTooltip(const QString &roiId,
                                      const QString &indexName,
                                      const PlantHealth &classifier,
                                      qint64 classifiedPixelCount) {
    QString tooltip = QString(
                          "<b>Классификация по индексу %1</b><br>"
                          "ROI: %2<br>"
                          "Классифицировано пикселей: %3<br><br>")
                          .arg(indexName.toHtmlEscaped())
                          .arg(roiId.toHtmlEscaped())
                          .arg(classifiedPixelCount);

    for (int healthClass = 1; healthClass <= 6; ++healthClass) {
        const QString color =
            QString::fromStdString(classifier.getClassColor(healthClass));

        const QString name =
            QString::fromUtf8(sam::kHealthClassesRussian[healthClass - 1]);

        tooltip += QString("<span style=\"color:%1;\">&#9632;</span> %2<br>")
                       .arg(color.toHtmlEscaped())
                       .arg(name.toHtmlEscaped());
    }

    tooltip += QString(
        "<br>Вне ROI и при невалидном значении индекса — "
        "прозрачный фон.");

    return tooltip;
}

}  // namespace

void MainWindowSatelliteComparator::classify_roi_by_indexes(
    const QString &roiId) {
    if (!m_is_image_created || !m_image_item ||
        m_image_item->pixmap().isNull()) {
        QMessageBox::warning(
            this, tr("Классификация по индексам"),
            tr("Сначала загрузите и отобразите спутниковый снимок."));
        return;
    }

    const bool isSingleSentinel = m_satelite_type == sad::SENTINEL_2A ||
                                  m_satelite_type == sad::SENTINEL_2B ||
                                  m_satelite_type == sad::SENTINEL_2C;

    if (!isSingleSentinel) {
        QMessageBox::warning(
            this, tr("Классификация по индексам"),
            tr("Этот вариант классификации работает с одиночным "
               "снимком Sentinel-2A, Sentinel-2B или Sentinel-2C.\n\n"
               "Для временного ряда используйте существующие "
               "инструменты анализа динамики индексов."));
        return;
    }

    auto *view = ui->graphicsView_satellite_image;
    auto *polygonItem = view->getPolygonById(roiId);

    if (!polygonItem) {
        QMessageBox::warning(this, tr("Классификация по индексам"),
                             tr("Область интереса не найдена."));
        return;
    }

    const QSize imageSize = m_image_item->pixmap().size();
    const QRect imageRect(QPoint(0, 0), imageSize);

    if (imageRect.isEmpty()) {
        return;
    }

    // Геометрию полигона переводим в локальные координаты изображения.
    // Снимок пути сохраняем до показа прогресса.
    QPainterPath polygonPath;
    polygonPath.setFillRule(Qt::OddEvenFill);
    polygonPath.addPolygon(polygonItem->polygon());
    polygonPath.closeSubpath();

    const QPainterPath scenePath = polygonItem->mapToScene(polygonPath);

    QPainterPath imagePath = m_image_item->mapFromScene(scenePath);

    // Координаты растровых пикселей начинаются с (0, 0),
    // даже если у QGraphicsPixmapItem задан offset.
    const QPointF imageOffset = m_image_item->offset();

    imagePath.translate(-imageOffset.x(), -imageOffset.y());

    const QRect roiRect =
        imagePath.boundingRect().toAlignedRect().intersected(imageRect);

    if (roiRect.isEmpty()) {
        QMessageBox::information(
            this, tr("Классификация по индексам"),
            tr("Область интереса не пересекает изображение."));
        return;
    }

    const QVector<double> waves = getWaves();

    if (waves.isEmpty()) {
        QMessageBox::warning(
            this, tr("Классификация по индексам"),
            tr("Не удалось получить длины волн загруженного снимка."));
        return;
    }

    // Оценка памяти: 6 RGBA-слоёв плюс временные изображения.
    // Реальный расход зависит от реализации QPixmap.
    const qint64 pixelCount = qint64(roiRect.width()) * roiRect.height();

    // Приблизительно: 6 индексированных масок,
    // 6 графических слоёв и временные буферы.
    // Фактический расход зависит от платформы.
    const qint64 estimatedBytes =
        pixelCount * (5 * kRoiClassificationIndexCount + 4);
    const double estimatedMiB = double(estimatedBytes) / (1024.0 * 1024.0);

    if (estimatedMiB > 512.0) {
        const auto answer = QMessageBox::question(
            this, tr("Классификация по индексам"),
            tr("Будет создано 6 масок размером с область интереса.\n"
               "Ориентировочный дополнительный расход памяти: "
               "%1 МиБ; фактический расход может быть выше.\n\n"
               "Продолжить?")
                .arg(estimatedMiB, 0, 'f', 0),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);

        if (answer != QMessageBox::Yes) {
            return;
        }
    }

    QProgressDialog progress(
        tr("Классификация пикселей области интереса…"), tr("Отмена"), 0,
        roiRect.height() + kRoiClassificationIndexCount, this);

    progress.setWindowTitle(tr("Классификация по индексам"));
    progress.setWindowModality(Qt::ApplicationModal);
    progress.setMinimumDuration(0);
    progress.setAutoClose(false);
    progress.setAutoReset(false);
    progress.setValue(0);

    try {
        std::vector<std::unique_ptr<PlantHealth>> classifiers;
        classifiers.reserve(kRoiClassificationIndexCount);

        // Классы временно храним только в прямоугольнике ROI.
        std::array<QImage, kRoiClassificationIndexCount> roiMasks;
        std::array<qint64, kRoiClassificationIndexCount> classifiedCounts = {
            {0, 0, 0, 0, 0, 0}};

        for (int i = 0; i < kRoiClassificationIndexCount; ++i) {
            classifiers.emplace_back(
                new PlantHealth(kRoiClassificationIndexNames[i].toStdString()));

            roiMasks[i] = QImage(roiRect.size(), QImage::Format_Indexed8);

            if (roiMasks[i].isNull()) {
                progress.close();

                QMessageBox::warning(
                    this, tr("Классификация по индексам"),
                    tr("Недостаточно памяти для масок области интереса."));
                return;
            }

            roiMasks[i].setColorTable(
                buildRoiClassificationColorTable(*classifiers[i]));

            roiMasks[i].fill(0);
        }

        qint64 insidePixelCount = 0;

        for (int localY = 0; localY < roiRect.height(); ++localY) {
            if (progress.wasCanceled()) {
                return;
            }

            const int imageY = roiRect.top() + localY;

            std::array<uchar *, kRoiClassificationIndexCount> rows;

            for (int i = 0; i < kRoiClassificationIndexCount; ++i) {
                rows[i] = roiMasks[i].scanLine(localY);
            }

            for (int localX = 0; localX < roiRect.width(); ++localX) {
                const int imageX = roiRect.left() + localX;

                const QPointF pixelCenter(imageX + 0.5, imageY + 0.5);

                if (!imagePath.contains(pixelCenter)) {
                    continue;
                }

                ++insidePixelCount;

                const QVector<double> values = getKsyValues(imageX, imageY);

                if (!hasUsableRoiClassificationSpectrum(waves, values)) {
                    continue;
                }

                const sam::BandIndicesValues bands =
                    getBandsValues(waves, values, m_satelite_type);

                const RoiIndexValues indices =
                    calculateRoiClassificationIndices(bands);

                for (int i = 0; i < kRoiClassificationIndexCount; ++i) {
                    const double value = indices[i];

                    if (!std::isfinite(value)) {
                        continue;
                    }

                    const int healthClass =
                        classifiers[i]->getHealthClass(value);

                    if (!classifiers[i]->isValidClass(healthClass)) {
                        continue;
                    }

                    rows[i][localX] = static_cast<uchar>(healthClass);

                    ++classifiedCounts[i];
                }
            }

            progress.setValue(localY + 1);
        }

        if (insidePixelCount == 0) {
            progress.close();

            QMessageBox::information(
                this, tr("Классификация по индексам"),
                tr("Внутри ROI нет центров пикселей изображения."));
            return;
        }

        bool hasAnyValidIndex = false;

        for (int i = 0; i < kRoiClassificationIndexCount; ++i) {
            if (classifiedCounts[i] > 0) {
                hasAnyValidIndex = true;
                break;
            }
        }

        if (!hasAnyValidIndex) {
            progress.close();

            QMessageBox::warning(
                this, tr("Классификация по индексам"),
                tr("Внутри ROI не удалось рассчитать ни одного "
                   "валидного значения индексов.\n"
                   "Проверьте наличие необходимых спектральных каналов."));
            return;
        }

        // До завершения подготовки все слои принадлежат unique_ptr.
        // При отмене или ошибке частичные результаты не попадут на сцену.
        std::vector<std::unique_ptr<QGraphicsPixmapItem>> preparedItems;
        preparedItems.reserve(kRoiClassificationIndexCount);

        for (int i = 0; i < kRoiClassificationIndexCount; ++i) {
            if (progress.wasCanceled()) {
                return;
            }

            progress.setLabelText(tr("Подготовка маски %1…")
                                      .arg(kRoiClassificationIndexNames[i]));

            const QPixmap pixmap = QPixmap::fromImage(roiMasks[i]);

            if (pixmap.isNull()) {
                progress.close();

                QMessageBox::warning(
                    this, tr("Классификация по индексам"),
                    tr("Не удалось создать графический слой маски."));
                return;
            }

            std::unique_ptr<QGraphicsPixmapItem> item(
                new QGraphicsPixmapItem(pixmap));

            item->setTransformationMode(Qt::FastTransformation);
            item->setAcceptedMouseButtons(Qt::NoButton);

            // Маска хранит только прямоугольник ROI.
            // Offset размещает его в координатах исходного изображения.
            // Визуальное положение маски на сцене.
            item->setOffset(imageOffset + QPointF(roiRect.topLeft()));
            item->setTransform(m_image_item->sceneTransform());

            // Положение растра маски в пиксельной сетке исходного снимка.
            // Экспортёр получает это значение через ExportOptions.
            item->setData(kResultRasterOriginDataKey,
                          QVariant::fromValue(roiRect.topLeft()));

            preparedItems.push_back(std::move(item));

            roiMasks[i] = QImage();

            progress.setValue(roiRect.height() + i + 1);
        }

        if (progress.wasCanceled()) {
            return;
        }

        progress.close();
        auto getUuidWithoutBraces = [](const QUuid &uuid) -> QString {
#if QT_VERSION >= QT_VERSION_CHECK(5, 11, 0)
            return uuid.toString(QUuid::WithoutBraces);
#else
            return uuid.toString().mid(1, 36);
#endif
        };
        const QString runId;
        getUuidWithoutBraces(runId);

        const qreal nextZ = view->getMaxZValue(m_scene);
        const qreal availableZ = qreal(Z_INDEX_ROI_AREA_POLYGON) - nextZ;

        // Новые маски располагаем выше результатов, но ниже ROI.
        const qreal zStep =
            availableZ > 0.0 ? availableZ / (kRoiClassificationIndexCount + 1.0)
                             : 0.0;

        for (int i = 0; i < kRoiClassificationIndexCount; ++i) {
            const QString layerId =
                QStringLiteral("Classification %1 | ROI %2 | %3")
                    .arg(kRoiClassificationIndexNames[i])
                    .arg(roiId)
                    .arg(runId);

            const QString tooltip = buildRoiClassificationTooltip(
                roiId, kRoiClassificationIndexNames[i], *classifiers[i],
                classifiedCounts[i]);

            QGraphicsPixmapItem *item = preparedItems[i].get();

            if (availableZ > 0.0) {
                item->setZValue(nextZ + i * zStep);
            } else {
                item->setZValue(qreal(Z_INDEX_ROI_AREA_POLYGON) - 0.5);
            }

            // item->setToolTip(tooltip);

            // Сначала регистрируем объект, затем создаём строку списка.
            // Для новых слоёв включён только первый индекс.
            item->setVisible(i == 0);

            m_scene->addItem(item);
            preparedItems[i].release();

            m_layers_search_result_items.insert(layerId, item);

            m_layer_legends.insert(
                layerId, buildRoiClassificationLegend(*classifiers[i]));

            m_layer_gui_list->addItemToList(
                layerId, tooltip, QColor(),
                i == 0 ? Qt::Checked : Qt::Unchecked);
        }

        m_scene->update();

        ui->statusbar->showMessage(
            tr("Создано 6 масок классификации по индексам. "
               "Показана NDVI; остальные включаются в списке слоёв."),
            10000);

    } catch (const std::bad_alloc &) {
        progress.close();

        QMessageBox::warning(this, tr("Классификация по индексам"),
                             tr("Недостаточно памяти для создания всех масок.\n"
                                "Уменьшите размер исходного изображения "
                                "или освободите оперативную память."));
    }
}

void MainWindowSatelliteComparator::openTiffAsLayer() {
    GDALAllRegister();
    const QString filePath = "HALS_selected_9bands.tif";

    GDALDataset *poDataset = static_cast<GDALDataset *>(
        GDALOpen(filePath.toUtf8().constData(), GA_ReadOnly));

    if (poDataset == nullptr) {
        qCritical() << "Не удалось открыть файл:" << filePath;
        return;
    }

    int width = poDataset->GetRasterXSize();
    int height = poDataset->GetRasterYSize();
    int bandCount = poDataset->GetRasterCount();

    qInfo() << "Разрешение изображения:" << width << "x" << height;
    qInfo() << "Количество каналов:" << bandCount;

    // --- 1. Считываем Геопривязку (Один раз, вне цикла!) ---
    double adfGeoTransform[6];
    if (poDataset->GetGeoTransform(adfGeoTransform) == CE_None) {
        m_gals_geo.ulX = adfGeoTransform[0];
        m_gals_geo.resX = adfGeoTransform[1];
        m_gals_geo.rotateX = adfGeoTransform[2];
        m_gals_geo.ulY = adfGeoTransform[3];
        m_gals_geo.rotateY = adfGeoTransform[4];
        m_gals_geo.resY = adfGeoTransform[5];
    } else {
        qWarning() << "Файл не содержит матрицы GeoTransform.";
    }

    // --- 2. Считываем Проекцию (Один раз) ---
    const char *wktProjection = poDataset->GetProjectionRef();
    if (wktProjection != nullptr && strlen(wktProjection) > 0) {
        OGRSpatialReference oSRS;
        char *pszTmp = const_cast<char *>(wktProjection);
        if (oSRS.importFromWkt(&pszTmp) == OGRERR_NONE) {
            if (oSRS.IsProjected()) {
                int bNorth = 0;
                int zone = oSRS.GetUTMZone(&bNorth);
                if (zone != 0) {
                    m_gals_geo.utmZone = zone;
                    m_gals_geo.isNorth = (bNorth != 0);
                }
            }
        }
    }

    // --- 3. Находим ROI Галса в географических координатах
    QString gals_roi_rect;
    QString arg_templ = "%1 %2\n";
    double lat, lon;
    getGeoCoordinatesUsingRotation(0, 0, m_gals_geo, lat, lon, true);
    gals_roi_rect.append(arg_templ.arg(lat).arg(lon));
    getGeoCoordinatesUsingRotation(width - 1, 0, m_gals_geo, lat, lon, true);
    gals_roi_rect.append(arg_templ.arg(lat).arg(lon));
    getGeoCoordinatesUsingRotation(width - 1, height - 1, m_gals_geo, lat, lon,
                                   true);
    gals_roi_rect.append(arg_templ.arg(lat).arg(lon));
    getGeoCoordinatesUsingRotation(0, height - 1, m_gals_geo, lat, lon, true);

    gals_roi_rect.append(arg_templ.arg(lat).arg(lon));
    QClipboard *clipboard = QApplication::clipboard();
    clipboard->setText(gals_roi_rect);
    // add_polygon_from_geo_route();
    lat = 53.5209;
    lon = 26.5876;
    QPoint dunaPixel(270, 1600);
    auto checkPixel = geoToPixelUsingRotation(53.5209, 26.5876, m_gals_geo);
    qDebug() << "checkPixel: " << checkPixel.x() << checkPixel.y();
    double tlat, tlon;
    qDebug() << "sentinel for GALS: "
             << getGeoCoordinatesUsingRotation(270, 1600, m_gals_geo, tlat,
                                               tlon, true);
    // = geoToPixel(
    //    lat, lon,
    //    m_gals_geo);  // предполагаем, что geoToPixel возвращает QPoint
    // qDebug() << "Duna pixel coords: " << dunaPixel.x() << "  " <<
    // dunaPixel.y();

    // --- 4. ЧТЕНИЕ ЗНАЧЕНИЙ КАНАЛОВ ДЛЯ ЦЕЛЕВОГО ПИКСЕЛЯ ---
    // Проверяем, что вычисленный пиксель лежит внутри растра
    if (dunaPixel.x() >= 0 && dunaPixel.x() < width && dunaPixel.y() >= 0 &&
        dunaPixel.y() < height) {
        qInfo() << QString("--- Значения каналов в пикселе (%1, %2) ---")
                       .arg(dunaPixel.x())
                       .arg(dunaPixel.y());

        // Цикл по всем 9 каналам
        for (int i = 1; i <= qMin(bandCount, 9); ++i) {
            GDALRasterBand *poBand = poDataset->GetRasterBand(i);
            if (poBand == nullptr) continue;

            float pixelValue = 0.0f;  // Переменная-буфер для одного пикселя

            // Читаем окно размером 1x1 пиксель
            CPLErr err = poBand->RasterIO(
                GF_Read,  // Режим: чтение
                dunaPixel.x(),  // X-координата нужного пикселя
                dunaPixel.y(),  // Y-координата нужного пикселя
                1, 1,  // Размер окна: 1 пиксель в ширину, 1 в высоту
                &pixelValue,  // Указатель на наш float-буфер
                1, 1,         // Размер буфера в памяти
                GDT_Float32,  // Тип данных, к которому GDAL должен привести
                              // значение
                0, 0);

            if (err == CE_None) {
                qInfo() << QString("Канал %1: %2").arg(i).arg(pixelValue);
            } else {
                qCritical() << "Ошибка чтения пикселя в канале" << i;
            }
        }
    } else {
        qWarning() << "Целевой пиксель dunaPixel находится за пределами "
                      "изображения!";
    }

    // 5. Закрываем датасет
    GDALClose(static_cast<GDALDatasetH>(poDataset));
}

bool MainWindowSatelliteComparator::savePolygonsToShapefile(
    const QVector<QGraphicsPolygonItem *> &polygonItems,
    const QVector<QString> &names, const QString &filePath, int epsgCode) {
    if (polygonItems.isEmpty()) {
        qWarning() << "Список полигонов пуст!";
        return false;
    }

    if (m_geo.resX == 0.0 || m_geo.resY == 0.0) {
        qCritical() << "Геопривязка снимка (m_geo) не инициализирована!";
        return false;
    }

    // 1. Регистрация векторных драйверов OGR (GDAL 1.x)
    OGRRegisterAll();

    // 2. Получение драйвера ESRI Shapefile
    OGRSFDriver *driver =
        OGRSFDriverRegistrar::GetRegistrar()->GetDriverByName("ESRI Shapefile");
    if (!driver) {
        qCritical() << "Драйвер ESRI Shapefile не найден!";
        return false;
    }

    // Удаляем существующий набор файлов Shapefile перед перезаписью
    if (QFile::exists(filePath)) {
        driver->DeleteDataSource(filePath.toUtf8().constData());
    }

    // 3. Создание источника данных
    OGRDataSource *dataSource =
        driver->CreateDataSource(filePath.toUtf8().constData(), nullptr);
    if (!dataSource) {
        qCritical() << "Не удалось создать файл:" << filePath;
        return false;
    }

    // 4. Исходная система координат снимка (WGS 84 / UTM) из m_geo
    OGRSpatialReference srcSRS;
    srcSRS.SetWellKnownGeogCS("WGS84");
    srcSRS.SetUTM(static_cast<int>(m_geo.utmZone), m_geo.isNorth ? 1 : 0);

    // Целевая система координат из аргумента epsgCode
    OGRSpatialReference dstSRS;
    if (dstSRS.importFromEPSG(epsgCode) != OGRERR_NONE) {
        qCritical() << "Неизвестный код EPSG:" << epsgCode;
        OGRDataSource::DestroyDataSource(dataSource);
        return false;
    }

    // Настраиваем трансформацию (если целевой EPSG отличается от UTM
    // снимка)
    OGRCoordinateTransformation *poCT = nullptr;
    if (!srcSRS.IsSame(&dstSRS)) {
        poCT = OGRCreateCoordinateTransformation(&srcSRS, &dstSRS);
        if (!poCT) {
            qCritical() << "Не удалось создать трансформацию из UTM в EPSG:"
                        << epsgCode << "Причина:" << CPLGetLastErrorMsg();
            OGRDataSource::DestroyDataSource(dataSource);
            return false;
        }
    }

    // Кодировка UTF-8 для кириллицы в атрибутах
    char **layerOptions = nullptr;
    layerOptions = CSLSetNameValue(layerOptions, "ENCODING", "UTF-8");

    // 5. Создание слоя с целевой системой координат dstSRS
    OGRLayer *layer = dataSource->CreateLayer("polygon_layer", &dstSRS,
                                              wkbPolygon, layerOptions);
    CSLDestroy(layerOptions);

    if (!layer) {
        qCritical() << "Не удалось создать слой!";
        if (poCT) OCTDestroyCoordinateTransformation(poCT);
        OGRDataSource::DestroyDataSource(dataSource);
        return false;
    }

    // Добавление полей id и name
    OGRFieldDefn idField("id", OFTInteger);
    layer->CreateField(&idField);

    OGRFieldDefn nameField("name", OFTString);
    nameField.SetWidth(254);
    layer->CreateField(&nameField);

    // Матрица перевода пикселей снимка в координаты UTM
    double geoTransform[6] = {m_geo.ulX, m_geo.resX,    m_geo.rotateX,
                              m_geo.ulY, m_geo.rotateY, m_geo.resY};

    // 6. Обход полигонов, перевод координат и запись в слой
    for (int i = 0; i < polygonItems.size(); ++i) {
        const QGraphicsPolygonItem *item = polygonItems[i];
        if (!item) continue;

        QPolygonF scenePolygon = item->mapToScene(item->polygon());
        if (scenePolygon.isEmpty()) continue;

        OGRFeature *feature = OGRFeature::CreateFeature(layer->GetLayerDefn());
        feature->SetField("id", i + 1);

        QString objName = (i < names.size() && !names[i].isEmpty())
                              ? names[i]
                              : QString("Polygon_%1").arg(i + 1);
        feature->SetField("name", objName.toUtf8().constData());

        OGRPolygon ogrPoly;
        OGRLinearRing ring;

        auto addGeoPoint = [&](const QPointF &pt) {
            double utmX = 0.0, utmY = 0.0;
            GDALApplyGeoTransform(geoTransform, pt.x(), pt.y(), &utmX, &utmY);
            ring.addPoint(utmX, utmY);
        };

        for (const QPointF &pt : scenePolygon) {
            addGeoPoint(pt);
        }

        // Замыкание кольца полигона
        if (scenePolygon.first() != scenePolygon.last()) {
            addGeoPoint(scenePolygon.first());
        }

        ogrPoly.addRing(&ring);

        // Перепроецируем полигон из UTM снимка в целевой epsgCode
        // (например, 4326)
        if (poCT && ogrPoly.transform(poCT) != OGRERR_NONE) {
            qCritical() << "Ошибка перепроецирования объекта:" << objName
                        << "Причина:" << CPLGetLastErrorMsg();
            OGRFeature::DestroyFeature(feature);
            OCTDestroyCoordinateTransformation(poCT);
            OGRDataSource::DestroyDataSource(dataSource);
            return false;
        }

        feature->SetGeometry(&ogrPoly);

        // 7. Запись объекта в слой
        if (layer->CreateFeature(feature) != OGRERR_NONE) {
            qCritical() << "Ошибка при записи объекта:" << objName;
            OGRFeature::DestroyFeature(feature);
            if (poCT) OCTDestroyCoordinateTransformation(poCT);
            OGRDataSource::DestroyDataSource(dataSource);
            return false;
        }

        OGRFeature::DestroyFeature(feature);
    }

    // 8. Освобождение ресурсов и сохранение на диск
    if (poCT) {
        OCTDestroyCoordinateTransformation(poCT);
    }
    OGRDataSource::DestroyDataSource(dataSource);

    return true;
}

void MainWindowSatelliteComparator::choosePointBySpeyaTOA(
    const QVector<double> &speyaTOA) {
    qDebug() << "speyaTOA" << speyaTOA;
    if (m_sentinel_data.empty()) {
        uts::showNoDataAvailable();
        return;
    }
    double bestResultEuclid = std::numeric_limits<double>::max();
    double bestResultAngle = std::numeric_limits<double>::max();
    int bestX = -1;
    int bestY = -1;
    int width = m_satellite_image.width();
    int height = m_satellite_image.height();
    for (int i = 0; i < height; ++i) {
        for (int j = 0; j < width; ++j) {
            auto speya = getSentinelSpeyaValues(j, i);
            speya.resize(10);
            bool isAllZero = std::all_of(speya.cbegin(), speya.cend(),
                                         [](double val) { return val == 0.0; });
            if (isAllZero) continue;
            // double result = euclideanDistance(speya, speyaTOA);
            double result2 = calculateSpectralAngle(speya, speyaTOA);
            if (std::isnan(result2)) continue;
            if (result2 < bestResultAngle) {
                // bestResultEuclid = result;
                bestResultAngle = result2;
                bestX = j;
                bestY = i;
            }
        }
    }
    qDebug() << "best result" << bestResultEuclid << "  " << bestX << " "
             << bestY;
    if (bestX == -1) {
        uts::showOperationFailed();
        return;
    }
    samplePointOnSceneChangedEvent(QPointF(bestX, bestY));
}

void MainWindowSatelliteComparator::openShapeFile() {
    auto shapes = loadShapeFile();
    if (shapes.empty()) {
        uts::showOperationFailed();
        return;
    }

    for (int i = 0; i < shapes.size(); ++i) {
        qDebug() << shapes[i].name;
        emit setROIpolygonsFromRouteWithName(shapes[i].pixels, shapes[i].name);
    }
}

void MainWindowSatelliteComparator::saveCheckedRoisToShapeFile() {
    QVector<QString> names;
    QVector<QGraphicsPolygonItem *> polygonItems;
    auto ids = m_layer_roi_list->getRoiIds();
    if (ids.empty()) return;
    for (int i = 0; i < ids.size(); ++i) {
        QString id = ids[i]->data(Qt::UserRole).toString();
        QString name = ids[i]->text();
        qDebug() << "Gui name: " << name << "__is: " << id;
        polygonItems.append(
            ui->graphicsView_satellite_image->getPolygonById(id));
        names.append(name);
    }
    QDir dir;
    dir.mkdir("shape_files");
    QString shapeName =
        QString("shape_files/%1.shp").arg(m_sentinel_metadata.product_uri);
    savePolygonsToShapefile(polygonItems, names, shapeName);
}

QVector<ShapePolygon> MainWindowSatelliteComparator::loadShapeFile(
    QString path) {
    QVector<ShapePolygon> resultPolygons;

    // 1. Открываем диалог выбора Shapefile
    QString shpPath;
    QFileInfo fi(path);
    if (!fi.exists() && !path.contains("shape_files/")) {
        shpPath = QFileDialog::getOpenFileName(
            this, tr("Выберите Shapefile"), QString(),
            tr("Shapefiles (*.shp);;All Files (*)"));
        if (shpPath.isEmpty()) {
            return resultPolygons;
        }
    } else {
        shpPath = path;
    }

    // Проверяем, что геопривязка снимка инициализирована
    if (m_geo.resX == 0.0 || m_geo.resY == 0.0) {
        qWarning() << "Геопривязка снимка (m_geo) не инициализирована";
        uts::showWarnigMessage("Ошибка геопривязки",
                               "Геопривязка снимка не инициализирована");
        return resultPolygons;
    }

    // Регистрируем драйверы OGR (для GDAL 1.x)
    OGRRegisterAll();

    // 2. Собираем массив GeoTransform из полей m_geo и считаем обратную
    // матрицу
    double geoTransform[6] = {m_geo.ulX, m_geo.resX,    m_geo.rotateX,
                              m_geo.ulY, m_geo.rotateY, m_geo.resY};

    double invGeoTransform[6];
    if (!GDALInvGeoTransform(geoTransform, invGeoTransform)) {
        qWarning()
            << "Ошибка вычисления обратной матрицы GeoTransform из m_geo";
        return resultPolygons;
    }

    // 3. Формируем целевую систему координат снимка (WGS 84 / UTM) из m_geo
    OGRSpatialReference dstSRS;
    dstSRS.SetWellKnownGeogCS("WGS84");
    dstSRS.SetUTM(static_cast<int>(m_geo.utmZone), m_geo.isNorth ? 1 : 0);

    // 4. Открываем Shapefile (API GDAL/OGR 1.x)
    OGRDataSource *poDS =
        OGRSFDriverRegistrar::Open(shpPath.toUtf8().constData(), FALSE);
    if (poDS == nullptr) {
        qWarning() << "Ошибка открытия Shapefile:" << shpPath;
        uts::showErrorMessage("Ошибка открытия Shapefile",
                              "Проверьте корректность входных данных.");
        return resultPolygons;
    }

    OGRLayer *poLayer = poDS->GetLayer(0);
    if (poLayer == nullptr) {
        OGRDataSource::DestroyDataSource(poDS);
        return resultPolygons;
    }

    // 5. Настраиваем перепроецирование (если CRS в Shapefile отличается от
    // UTM снимка)
    OGRSpatialReference *shpSRS = poLayer->GetSpatialRef();
    OGRCoordinateTransformation *poCT = nullptr;

    if (shpSRS != nullptr && !shpSRS->IsSame(&dstSRS)) {
        poCT = OGRCreateCoordinateTransformation(shpSRS, &dstSRS);
        if (poCT == nullptr) {
            qWarning()
                << "Не удалось создать трансформацию координат в UTM зону"
                << m_geo.utmZone;
        }
    }

    // Ищем индекс атрибутивного поля "name" (или "zone") в таблице .dbf
    OGRFeatureDefn *poFDefn = poLayer->GetLayerDefn();
    int nameFieldIdx = poFDefn->GetFieldIndex("name");
    if (nameFieldIdx == -1) {
        nameFieldIdx = poFDefn->GetFieldIndex("zone");
    }

    // 6. Читаем все полигоны слоя
    poLayer->ResetReading();
    OGRFeature *poFeature = nullptr;
    int fallbackIndex = 1;

    while ((poFeature = poLayer->GetNextFeature()) != nullptr) {
        // Извлекаем имя объекта из таблицы атрибутов (если поля нет —
        // генерируем Polygon_N)
        QString featureName;
        if (nameFieldIdx != -1 && poFeature->IsFieldSet(nameFieldIdx)) {
            featureName =
                QString::fromUtf8(poFeature->GetFieldAsString(nameFieldIdx));
        } else {
            featureName = QString("Polygon_%1").arg(fallbackIndex);
        }
        ++fallbackIndex;

        OGRGeometry *poGeometry = poFeature->GetGeometryRef();
        if (poGeometry != nullptr) {
            if (poCT != nullptr && poGeometry->transform(poCT) != OGRERR_NONE) {
                qWarning() << "Ошибка перепроецирования объекта:"
                           << featureName;
                OGRFeature::DestroyFeature(poFeature);
                continue;
            }

            // Вспомогательная лямбда для конвертации одного OGRPolygon в
            // пиксели
            auto appendPolygonRing = [&](OGRPolygon *poly,
                                         const QString &polyName) {
                if (poly == nullptr) return;
                OGRLinearRing *poRing = poly->getExteriorRing();
                if (poRing == nullptr) return;

                ShapePolygon item;
                item.name = polyName;

                int numPoints = poRing->getNumPoints();
                item.pixels.reserve(numPoints);

                for (int i = 0; i < numPoints; ++i) {
                    double dPx = 0.0, dPy = 0.0;
                    GDALApplyGeoTransform(invGeoTransform, poRing->getX(i),
                                          poRing->getY(i), &dPx, &dPy);

                    int px = static_cast<int>(std::floor(dPx));
                    int py = static_cast<int>(std::floor(dPy));
                    if (px < 0 || px > m_satellite_image.width() || py < 0 ||
                        py > m_satellite_image.height()) {
                        break;
                    }
                    item.pixels.append(QPoint(px, py));
                }

                if (!item.pixels.isEmpty()) {
                    resultPolygons.append(item);
                }
            };

            OGRwkbGeometryType geomType =
                wkbFlatten(poGeometry->getGeometryType());

            if (geomType == wkbPolygon) {
                appendPolygonRing(static_cast<OGRPolygon *>(poGeometry),
                                  featureName);
            } else if (geomType == wkbMultiPolygon) {
                OGRMultiPolygon *poMulti =
                    static_cast<OGRMultiPolygon *>(poGeometry);
                int numGeoms = poMulti->getNumGeometries();
                for (int j = 0; j < numGeoms; ++j) {
                    QString partName =
                        (numGeoms > 1)
                            ? QString("%1_%2").arg(featureName).arg(j + 1)
                            : featureName;
                    appendPolygonRing(
                        static_cast<OGRPolygon *>(poMulti->getGeometryRef(j)),
                        partName);
                }
            }
        }

        OGRFeature::DestroyFeature(poFeature);
    }

    // 7. Освобождаем память
    if (poCT != nullptr) {
        OCTDestroyCoordinateTransformation(poCT);
    }
    OGRDataSource::DestroyDataSource(poDS);

    return resultPolygons;
}
