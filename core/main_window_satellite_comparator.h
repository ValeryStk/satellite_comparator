#ifndef MAIN_WINDOW_SATELLITE_COMPARATOR_H
#define MAIN_WINDOW_SATELLITE_COMPARATOR_H

#include <sattelite_comparator.h>

#include <QMainWindow>
#include <cstdint>

#include "AtmCorrectionMainWindow.h"
#include "QComboBox"
#include "QDoubleSpinBox"
#include "QtConcurrent/QtConcurrent"
#include "bekas/GuiModules/UasvViewWindow.h"
#include "cross_square.h"
#include "dynamic_checkbox_widget.h"
#include "geotiff_result_exporter.h"
#include "layer_list.h"
#include "qcustomplot_pro.h"
#include "satellite_graphics_view.h"
#include "satellites_structs.h"
#include "spectral_indices_widget.h"
#include "udpjsonrpc.h"

QT_BEGIN_NAMESPACE
namespace Ui {
class MainWindowSatelliteComparator;
}
QT_END_NAMESPACE

struct ShapePolygon {
    QString name;  // Атрибут (имя полигона из .dbf)
    QVector<QPoint> pixels;  // Контур в пиксельных координатах снимка
};

// Результат расчета градиентной маски для ROI.
struct GradientMaskResult {
    int xSize = 0;
    int ySize = 0;

    QVector<int> classes;  // -1 = нет данных, 0..5 = класс состояния
    QVector<double> gradients;  // G для каждого пикселя
    QVector<double> r2;         // R² для каждого пикселя

    bool isValid() const {
        return xSize > 0 && ySize > 0 && classes.size() == xSize * ySize &&
               gradients.size() == xSize * ySize && r2.size() == xSize * ySize;
    }
};

/*!\n * \\brief Класс главного окна программы\n * Предназначен для отображения
 * загруженных спутниковых данных,\n * управления поиском, визуализации
 * градиентов усыхания для временного ряда,\n * отображения спектральных данных
 * для текущего пикселя\n */

class MainWindowSatelliteComparator : public QMainWindow {
    Q_OBJECT

public:
    //! Конcтруктор
    explicit MainWindowSatelliteComparator(const QString path2File = "",
                                           const int idContext = -1);

    //! Деструктор
    ~MainWindowSatelliteComparator();

signals:
    void setROIpolygonFromRoute(QVector<QPoint> route);
    void setROIpolygonsFromRouteWithName(QVector<QPoint> route,
                                         const QString name);

private slots:

    void create_index_dynamic_maps(const QString &roiId);

    //! Слот переключения обработки движения мыши по сцене
    void toggleMouseTracking();

    //! Слот для изменения отображения каналов одиночного изображения
    void change_bands_and_show_image();

    //! Слот для изменения каналов для временного ряда (загружается базовое
    //! изображение - самый поздний момент времени)
    void change_bands_and_show_image(const QVector<sad::BAND_DATA> &band_data);
    //! Слот изменения каналов
    void change_bands();

    //! Слот отображения слоя
    //! \param id - идентификатор слоя
    void show_layer(const QString &id);

    //!
    //! \brief Слот сокрытия слоя
    //! \param id - идентификатор слоя
    //!
    void hide_layer(const QString &id);

    //!
    //! \brief Слот для удаления слоя со сцены
    //! \param id - идентификатор слоя
    //!
    void remove_scene_layer(const QString &id);

    //!
    //! \brief Слот для экспорта в геотиф
    //! \param id - идентификатор слоя
    //!
    void exportSearchResultToGeoTiff(const QString &id);
    //!
    //! \brief Слот для добавления региона интереса в список
    //! \param id - идентификатор региона интереса
    //!
    void add_roi_to_gui_list(const QString &id);

    //!
    //! \brief  Слот для расчёта среднего КСЯ по области
    //! \param id - идентификатор региона интереса
    //!
    void show_roi_average(const QString &id);

    void show_roi_average_cati(const QString &id);

    void show_roi_average_sen2cor(const QString &id);

    void set_roi_average_for_cati(const QString &id);

    void add_polygon_from_geo_route();

    //!
    //! \brief  Слот для отправки данных внутри региона интереса в матлаб
    //! \param id - идентификатор региона интереса
    //!
    void send_roi_spectrs_to_matlab(const QString &id);

    //!
    //! \brief Слот расчёта градиента усыхания
    //! \param id - идентификатор региона интереса
    //!
    void calculate_time_row_gradient(const QString &id);

    //! Слот для открытия данных Landsat 9
    void openLandsat9HeaderData();

    //! Слот для открытия данных Landsat 8
    void openLandsat8HeaderData();

    //! Слот для открытия данных Sentinel 2 уровя L2A (атмкорр)
    void openSentinel2_l2a_HeaderData(QString headerName = "");

    //! Слот для открытия данных Bekas
    void openBekasSpectraData();

    //! Слот для открытия временного ряда
    void openTimeRowData();

    //! Слот для нахождения области. Используется метрика выбранная
    //! пользователем.
    void findAreasUsingSelectedMetric();

    //! Центрирование сцены на пикселе, который находится в центре перекрестия
    //! выбора образца для поиска
    void centerSceneOnCrossSquare();

    //! \brief  Слот обработки события изменения положения курсора мыши на сцене
    //! \param pos - текущая точка под курсором
    void cursorPointOnSceneChangedEvent(QPointF pos);

    //! \brief Слот обработки события выбора образца для поиска
    //! \param pos - выбранная точка изображения
    void samplePointOnSceneChangedEvent(QPointF pos);

    //! \brief openCommonLandsatHeaderData
    //! \param satellite_name - имя спутника
    void openCommonLandsatHeaderData(const QString &satellite_name);

    //! \brief openCommonSentinelHeaderData
    //! \param satellite_name
    void openCommonSentinelHeaderData(const QString &satellite_name,
                                      const QString &headerName);

    //! \brief processBekasDataForComparing
    //! \param x
    //! \param y
    void processBekasDataForComparing(const QVector<double> &x,
                                      const QVector<double> &y);
    //!
    //! \brief showGoogleMap
    //!
    void showGoogleMap();

    //!
    //! \brief resetColorsToDefaultRGB
    //!
    void resetColorsToDefaultRGB();

    //!
    //! \brief handleJsonRpcResult
    //! \param result
    //!
    void handleJsonRpcResult(const QJsonValue &result);

    //!
    //! \brief processTestMatlabRequest
    //! \param params
    //!
    void processTestMatlabRequest(const QVariantMap &params);

    //!
    //! \brief processpClassifiedBecasSpectraMatlabRequest
    //! \param params
    //!
    void processpClassifiedBecasSpectraMatlabRequest(const QVariantMap &params);

    //!
    //! \brief processpClassifiedMultiSpecMatlabRequest
    //! \param params
    //!
    void processpClassifiedMultiSpecMatlabRequest(const QVariantMap &params);

    //!
    //! \brief updateImage
    //!
    void updateImage();

    void runChangeDetectionMethod(const QString &polygonId);

    void sendSpectrToMatlab();

    void loadSentinelTOA();

    void loadSentinelTOA_60m();

    // Загрузка данных Sen2Cor для сравнения с различными методами атмосферной
    // коррекции
    void loadSentinelSen2Cor();

    void loadSentinelSen2Cor_60m();

    void setCursorByGeo();

    void setExternalSampleFromClipboard();

    //! Слот пересчёта базового изображения при изменении параметров
    //! персентильного растяжения (lowPct, highPct, gamma)
    void onStretchParamsChanged();

    void createImageWithAtmCorrecton();

    void calculateSen2CorCATIaccuracy();

    void basePixelAnalyzer();

    void save_cati_as_geotiff(const QString id);

    void saveCATIasGeoTiff();

    void on_action_load_hyper_spectral_data_triggered();

    void export_roi_indexes_dynamics(const QString &roiId);

    void classify_roi_by_indexes(const QString &roiId);

    void openTiffAsLayer();

    bool savePolygonsToShapefile(
        const QVector<QGraphicsPolygonItem *> &polygonItems,
        const QVector<QString> &names, const QString &filePath,
        int epsgCode = 4326);

    void choosePointBySpeyaTOA(const QVector<double> &speyaTOA);
    void openShapeFile();
    void saveCheckedRoisToShapeFile();

private:
    //! \brief Указатель на графический интерфейс пользователя главного окна
    //! программы
    Ui::MainWindowSatelliteComparator *ui;

    // Строит карту классов для пикселей внутри ROI по временному ряду одного
    // индекса. Для каждого пикселя собирает временной ряд, считает линейный
    // тренд и присваивает класс состояния по порогам градиента. indexType: 0 —
    // NDVI, 1 — NDMI.
    GradientMaskResult buildGradientClassMap(
        const QVector<QPointF> &insidePoints, const QVector<double> &julianDays,
        int xSize, int ySize, int indexType);

    // Формирует итоговую карту классов на основе двух ранее рассчитанных масок:
    // NDVI и NDMI.
    GradientMaskResult buildCombinedGradientClassMap(
        const GradientMaskResult &ndviMask, const GradientMaskResult &ndmiMask);

    // Преобразует рассчитанную карту классов в визуальный RGBA-слой и
    // возвращает готовый QGraphicsPixmapItem для добавления на сцену.
    // Невалидные пиксели остаются прозрачными.
    QGraphicsPixmapItem *buildGradientMaskItem(
        const GradientMaskResult &mask,
        const QColor &layerColorHint = QColor());

    //! \brief отображение RGB. Вызывается из change_bands_and_show_image
    void showRgbImage(const uint16_t *r, const uint16_t *g, const uint16_t *b,
                      int width, int height, double lowPct = 0.02,
                      double highPct = 0.98, double gamma = 1.15,
                      const uint16_t *cloudMask = nullptr);

    //! \brief Виджет временного ряда
    QWidget m_time_row_widget;
    QDockWidget m_time_row_spectralIndicesDock;

    //! \brief Текстовое поле для оотображения географических координат
    QLabel *m_label_scene_coord;

    QLabel *m_label_date_time;

    //! \brief Графическая сцена
    QGraphicsScene *m_scene;

    //! \brief Объект изображения графической сцены
    QGraphicsPixmapItem *m_image_item = nullptr;

    //!
    //! \brief m_layers_search_result_items
    //!
    QHash<const QString, QGraphicsPixmapItem *> m_layers_search_result_items;

    //!
    //! \brief m_layers_roi_items
    //!
    QHash<const QString, QGraphicsPolygonItem *> m_layers_roi_items;

    //!
    //! \brief m_scene_cross_square_item
    //!
    CrossSquare *m_scene_cross_square_item;

    //!
    //! \brief m_satelite_type
    //!
    sad::SATELLITE_TYPE m_satelite_type = sad::UNKNOWN_SATELLITE;

    //!
    //! \brief m_dynamic_checkboxes_widget
    //!
    DynamicCheckboxWidget *m_dynamic_checkboxes_widget;

    //!
    //! \brief m_sat_comparator
    //!
    SatteliteComparator *m_sat_comparator;

    //!
    //! \brief getLandSat9BandsFromTxtFormat
    //! \param path
    //! \param available_gui_bands
    //! \return
    //!
    QStringList getLandSat9BandsFromTxtFormat(
        const QString &path, QList<QString> &available_gui_bands);

    //!
    //! \brief getLandSatSpaceCraftIDFromTxtFormat
    //! \param path
    //! \return
    //!
    QString getLandSatSpaceCraftIDFromTxtFormat(const QString &path);

    //!
    //! \brief fillLandSat9ReflectanceMultAdd
    //! \param path
    //!
    void fillLandSat9ReflectanceMultAdd(const QString &path);

    //!
    //! \brief fillLandSat9GeoData
    //! \param path
    //!
    void fillLandSat9GeoData(const QString &path);

    //!
    //! \brief clearLandsat9DataBands
    //!
    void clearLandsat9DataBands();

    //!
    //! \brief cursorPointOnSceneChangedEventTimeRow
    //! \param pos
    //! \param is_landsat
    //!
    inline void cursorPointOnSceneChangedEventTimeRow(const QPointF &pos,
                                                      const bool is_landsat);

    //!
    //! \brief readTiff
    //! \param path
    //! \param xSize
    //! \param ySize
    //! \return
    //!
    uint16_t *readTiff(const QString &path, int &xSize, int &ySize);

    //!
    //! \brief read_landsat_bands_data
    //! \param file_names
    //!
    void read_landsat_bands_data(const QStringList &file_names);
    QVector<double> getLandsat8Speya(const int x, const int y);
    inline QVector<double> getLandsat8Ksy(const int x, const int y);

    QString m_root_path;  //!< Путь к открытой корневой директории
    QImage m_satellite_image;  //!< Базовое RGB изображение спутника
    uint16_t *m_landsat9_data_bands[LANDSAT_BANDS_NUMBER] = {
        nullptr};  //!< Данные каналов для каждого канала
    QPair<int, int> m_landsat9_bands_image_sizes
        [LANDSAT_BANDS_NUMBER];  //!< Размеры изображений для каждого канала
    bool
        m_landsat9_missed_channels[LANDSAT_BANDS_NUMBER];  //!< Не доступные для
                                                           //!< загрузки каналы

    double m_radiance_mult_add_arrays[LANDSAT_BANDS_NUMBER]
                                     [2];  //!< Коэффициенты привидения значений
                                           //!< АЦП в СПЭЯ
    double m_reflectance_mult_add_arrays[LANDSAT_BANDS_NUMBER]
                                        [2];  //!< Коэффициенты привидения
                                              //!< значений АЦП в КСЯ
    double m_lattitude = NAN;  //!< географическая широта для выбранного пикселя
    double m_longitude =
        NAN;  //!< географическая долгота для выбранного пикселя
    quint32 m_x_image = 0;
    quint32 m_y_image = 0;

    bool m_is_image_created;  //!< флаг созданного базового изображения
    bool m_is_bekas;  //!< флаг использования образца БЕКАС
    bool m_is_external_spectr;
    LayerList *m_layer_gui_list;  //!< Список базовых слоёв
    LayerList *m_layer_roi_list;  //!< Список областей интересов
    QCustomPlot_pro *m_preview_plot;  //!< Объект для отображения графика КСЯ
                                      //!< для пикселя под курсором
    QComboBox *
        m_comboBox_calculation_method;  //!< Комбобокс для выбора метрики поиска
    QVector<double> m_landsat9_sample;  //!< Образец для поиска Landsat 9
    QVector<double> m_sentinel_sample;  //!< Образец для поиска Sentinel
    QVector<double> m_bekas_sample;  //!< Образец для поиска БЕКАС

    QDoubleSpinBox *euclid_param_spinbox;
    QGraphicsTextItem *m_scene_text_item_metric_value;
    UasvViewWindow *bekas_window;

    //! Отрисовка точек после расчета близости по спек. метрике
    void paintSamplePoints(const QColor &color);

    //! Отрисовка точек после классификации Матлабом по данным
    //! мультиспектрального изображения
    void paintMultiSpecPoints(const QVector<int> &pixelX,
                              const QVector<int> &pixelY,
                              const QVector<QColor> &colors,
                              const QVector<int> &clusterIndexes);

    QString getGeoCoordinates(const double x, const double y,
                              const sad::geoTransform &geo, double &latitude,
                              double &longitude, bool isStringReturn);
    QPointF geoToPixel(double latitude, double longitude,
                       const sad::geoTransform &gt);

    QPoint geoToPixelUsingRotation(double latitude, double longitude,
                                   const sad::geoTransform &gt);

    QString getGeoCoordinatesUsingRotation(const int x, const int y,
                                           const sad::geoTransform &geo,
                                           double &latitude, double &longitude,
                                           bool isStringReturn);

    inline double euclideanDistance(const QVector<double> &v1,
                                    const QVector<double> &v2) noexcept;

    inline double calculateSpectralAngle(const QVector<double> &S1,
                                         const QVector<double> &S2);

    sad::geoTransform m_geo;
    sad::geoTransform m_sen2cor_geo;
    sad::geoTransform m_gals_geo;

    void processLayer(uchar *layer, int xSize, int yStart, int yEnd,
                      const QVector<double> sample, QColor color,
                      int offsetStart);

    sad::SENTINEL_METADATA m_sentinel_metadata;

    void initSentinelStructs();
    void initLandsatStructs();
    void setUpPreviewPlot();
    void setUpToolWidget();
    void makeConnectsForMenuActions();
    void addBaseItemsToScene();

    QVector<sad::BAND_DATA> m_sentinel_data;
    QVector<sad::BAND_DATA> m_landsat_data;  // UNUSED

    // используется для сравнения атмосферной коррекции
    // с методом sen2cor
    sad::SENTINEL_METADATA m_sentinel_metadata_for_sen2cor;
    QVector<sad::BAND_DATA> m_sen2cor_data;
    uint16_t *mask_for_sen2cor_data;

    void read_sentinel2_bands_data(QVector<sad::BAND_DATA> &data,
                                   const QString &root_path);
    void read_sentinel2_bands_data_60m(QVector<sad::BAND_DATA> &data,
                                       const QString &root_path);

    void gdal_start_driver();
    void gdal_close_driver();

    QPair<QVector<double>, QVector<double>> getSentinelKsy(const int x,
                                                           const int y);
    //! \brief получение длин волн для данных Сентинел
    QVector<double> getSentinelWaves();

    //! \brief получение значений КСЯ для Сентинел
    //! \param x, y - координаты пикселя
    QVector<double> getSentinelKsyValues(const int x, const int y);

    QVector<double> getSen2CorKsy(const int x, const int y);

    QVector<double> getSentinelSpeyaValues(const int x, const int y);

    //! \brief получение значений КСЯ для любого спутника
    //! \param x
    //! \param y
    QVector<double> getKsyValues(const int x, const int y);

    //! \brief получение длин волн для любого спутника
    QVector<double> getWaves();

    void clear_satellite_data();
    void clear_all_layers();

    QHash<QString, sad::geoTransform> extractGeoPositions(
        const QString &xmlFilePath);
    int extractUTMZoneFromXML(const QString &xmlFilePath,
                              sad::geoTransform &gt);
    QDateTime getDateTimeFromXML(const QString &xmlFilePath);

    QImage createModifiedImage(const QImage &img, double coefSat,
                               double coefLight);
    void initUdpRpcConnection();
    UdpJsonRpc *m_rpc;

    QVector<sad::BAND_DATA> getDataFromJsonForLandsat8_9_TimeRow(
        const QString &headerName, sad::LANDSAT_METADATA_FILE &landsat_metadata,
        sad::geoTransform &gt);

    QVector<sad::BAND_DATA> getDataForSentinel_TimeRow(
        const QString &headerName, sad::SATELLITE_TYPE st,
        sad::SENTINEL_METADATA &metadata, sad::geoTransform &gt);

    QVector<QVector<sad::BAND_DATA>> m_time_row;
    QVector<sad::SENTINEL_METADATA> m_time_row_sentinel_metadatas;
    QVector<sad::QA_MASK_DATA> m_time_row_qa_mask;
    QVector<sad::geoTransform> m_time_row_geo;
    sad::geoTransform getGeo(const QJsonObject &jo);

    QVector<QImage> get_cropedImages_for_time_row(
        const QVector<QVector<sad::BAND_DATA>> &m_time_row,
        sad::SATELLITE_TYPE st);
    QCustomPlot_pro *time_row_indexes_plot;
    QCustomPlot_pro *m_speya_plot;
    QDockWidget *m_speyaDock;
    QPair<QVector<double>, QVector<QString>> m_time_row_dates_unix_time;
    void showTimeRowIndexesDataViaPlot(QVector<double> &&ndvis,
                                       QVector<double> &&ndmis);
    bool isDataCloudShadow_OK(QVector<QPointF> &points);
    void paintTimeRowBadForest(const QColor &color);

    sad::NDMI_NDVI_TIME_ROW getIndexesForTimeRow(
        const QVector<QPointF> &points);
    double calculate_slope(const QVector<double> &values);

    SpectralIndicesWidget *m_spectralWidget;
    QDockWidget *m_spectralDock;
    void setUpUi();
    void deleteTimeRowData();
    void loadMaskForSentinelMenu();
    uint16_t *loadMaskForSentinel(int &width, int &height,
                                  const QString &rootPath);

    uint16_t *loadSCLForSentinel(int &width, int &height,
                                 const QString &rootPath);

    uint16_t *loadSCLForSentinel_60m(int &width, int &height,
                                     const QString &rootPath);

    bool saveSentinelToGeoTiff(const QVector<sad::BAND_DATA> &bands,
                               const sad::geoTransform &gt,
                               const QString &outputFilePath);

    QHash<QString, QPair<QDockWidget *, QAction *>> view_names_keys_and_docks;

    void checkViewStatesExists();
    void loadViewStates();
    void saveViewStates();
    void restartApplication(const QString path, int id);
    void handleRestartedApplication(const QString path, const int id);
    void openSentinelTOA(QString headerName);
    void openSentinelTOA_60m(QString headerName);
    QVector<ShapePolygon> loadShapeFile(QString path = "");

    bool m_mouse_tracking_enabled = true;
    QShortcut *m_toggle_mouse_tracking_shortcut;
    AtmCorrectionMainWindow m_ac;
    QDockWidget *m_acDock;

    // Параметры персентильного растяжения гистограммы
    double m_lowPct = 0.02;
    double m_highPct = 0.98;
    double m_gamma = 1.15;

    // Сырые данные для пересчёта при изменении параметров растяжения
    const uint16_t *m_current_r = nullptr;
    const uint16_t *m_current_g = nullptr;
    const uint16_t *m_current_b = nullptr;
    const uint16_t *m_current_mask = nullptr;
    int m_current_w = 0;
    int m_current_h = 0;

    QHash<QString, GeoTiffClassLegend> m_layer_legends;
};
#endif  // MAIN_WINDOW_SATELLITE_COMPARATOR_H
