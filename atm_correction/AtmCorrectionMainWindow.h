#ifndef ATMCORRECTIONMAINWINDOW_H
#define ATMCORRECTIONMAINWINDOW_H

#include <qcustomplot.h>

#include <QMainWindow>

#include "bands_widget.h"
#include "calculation_solver.h"
#include "qcustomplot_pro.h"

namespace Ui {
class AtmCorrectionMainWindow;
}

class AtmCorrectionMainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit AtmCorrectionMainWindow(QWidget* parent = nullptr);
    ~AtmCorrectionMainWindow();
    void setSunZenitAngle(const double value);
    void setSunAzimutAngle(const double value);
    void setCaptureZenitAngle(const double value);
    void setCaptureAzimutAngle(const double value);
    void updateBasePixel(QVector<double> pixel_bands);
    void updateSatelliteType(const QString& satName);
    void showAlbedoUnderCursor(QVector<double> speya_values,
                               QVector<double> sen2cor_ksy_values,
                               int classNum = 0);
    QVector<double> getAlbedoBySpeya(const QVector<double>& speya_values,
                                     int classNum = 0);
    void showSentinelClassName(const QString className);
    QVector<double> calculateAlbedo(QVector<double> speya, int classNum = 0);

    void setIsTOASentinelLoaded(bool newIsTOASentinelLoaded);

    bool getIsTOASentinelLoaded() const;
    bool getIsBasePixelChoosedAndProcessed() const;
    void setIsResolution60m(bool value);

private slots:
    void on_pushButton_calculateBlack_clicked();
    void showResult(result_values);
    void on_comboBox_satellite_type_currentIndexChanged(const QString& arg1);

private:
    Ui::AtmCorrectionMainWindow* ui;
    bool isTOASentinelLoaded = false;
    bool isBasePixelProcessed = false;
    bool isResolution60m = false;
    BandsWidget* bands_widget;
    QCustomPlot_pro* atm_params_plot;
    QVector<double> m_central_waves;
    QVector<double> base_pixel_speya_values;
    QVector<double> etalon_speyaTOA;
    QString base_pixel_speya_valuesStr;
    result_values m_atm_cor_result;
    QMap<QString, QPoint> cellMap;
    QCustomPlot_pro* fitting_plot;
    // Метод для получения вещественного числа из ячейки по имени
    double getCellValue(const QString& name);

    // Метод для записи вещественного числа в ячейку по имени
    void setCellValue(const QString& name, double value, int precision = 2);

    void setCellStringValue(const QString& name, const QString text);
    void updateInitialValues();
    void copyDataFromPlotToClipboard(const int plotNumber);
    // void solve_dark_pixels(const QString& satellite_name,
    // const QVector<double>& dark_pixels);
signals:
    void resolveBlack(const QString& satellite_name,
                      const QVector<double>& dark_pixels);
    void responseForCreatingImage();
    void responseForLoadingSen2CorData();
    void responseForLoadingSen2CorData_60m();
    void responseForSavingCATItoGeoTiff(QPrivateSignal);
    void calculateStatisticSen2Cor_CATI();
    void findBasePixels();
    void findBasePixelBySpeyaTOA(const QVector<double>& speyaTOA);
};

#endif  // ATMCORRECTIONMAINWINDOW_H
