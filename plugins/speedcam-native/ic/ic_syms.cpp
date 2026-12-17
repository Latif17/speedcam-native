#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "ic_syms.h"

#include <dlfcn.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define IC_SYM_ENTRY(field, sym, next, req) \
    { (sym), offsetof(IcSyms, field), (next), (req) }

static const IcSymSpec kIcSymTable[] = {
    IC_SYM_ENTRY(QApplication_exec, "_ZN12QApplication4execEv", 1u, 1u),
    IC_SYM_ENTRY(TileRenderer_setup, "_ZN10NativeMaps12TileRenderer5setupEPNS_12TileProviderERK5QRectRKNS_12MapTransformENS_17CompositeTileTypeE", 1u, 1u),
    IC_SYM_ENTRY(TileRenderer_drawLabels, "_ZN10NativeMaps12TileRenderer10drawLabelsER8QPainterRK7QRegion", 1u, 1u),

    IC_SYM_ENTRY(ClusterUtils_layoutScale, "_ZN12ClusterUtils11layoutScaleEv", 0u, 1u),
    IC_SYM_ENTRY(VehicleUtils_rightHandDrive, "_ZN12VehicleUtils14rightHandDriveEv", 0u, 1u),
    IC_SYM_ENTRY(MapTransform_projectedViewPixelsFromLatLng, "_ZNK10NativeMaps12MapTransform29projectedViewPixelsFromLatLngERK18LocationCoordinate", 0u, 1u),
    IC_SYM_ENTRY(LocationCoordinate_ctor_dd, "_ZN18LocationCoordinateC1Edd", 0u, 1u),
    IC_SYM_ENTRY(LocationCoordinate_dtor, "_ZN18LocationCoordinateD1Ev", 0u, 1u),

    IC_SYM_ENTRY(DisplayDevice_mDisplays, "_ZN13DisplayDevice9mDisplaysE", 0u, 1u),
    IC_SYM_ENTRY(ViewFactory_createContainer, "_ZN11ViewFactory15createContainerEP11DisplayViewRK5Style", 0u, 1u),
    IC_SYM_ENTRY(ViewFactory_createImage, "_ZN11ViewFactory11createImageEP11DisplayViewP12DisplayImageRK5Style", 0u, 1u),
    IC_SYM_ENTRY(ViewFactory_createLabel, "_ZN11ViewFactory11createLabelEP11DisplayViewRK7QStringRK5Style", 0u, 1u),

    IC_SYM_ENTRY(DisplayView_show, "_ZN11DisplayView4showEb", 0u, 1u),
    IC_SYM_ENTRY(DisplayView_raise, "_ZN11DisplayView5raiseEPS_", 0u, 1u),
    IC_SYM_ENTRY(DisplayView_lower, "_ZN11DisplayView5lowerEPS_", 0u, 1u),
    IC_SYM_ENTRY(DisplayView_moveTo, "_ZN11DisplayView6moveToEiifN17InterpolatedValue8EaseTypeEf", 0u, 1u),
    IC_SYM_ENTRY(DisplayView_resizeTo, "_ZN11DisplayView8resizeToEiifN17InterpolatedValue8EaseTypeEf", 0u, 1u),
    IC_SYM_ENTRY(DisplayView_setHeight, "_ZN11DisplayView9setHeightEifN17InterpolatedValue8EaseTypeEf", 0u, 1u),
    IC_SYM_ENTRY(DisplayView_fadeIn, "_ZN11DisplayView6fadeInEfN17InterpolatedValue8EaseTypeEf", 0u, 1u),
    IC_SYM_ENTRY(DisplayView_setBackgroundColor, "_ZN11DisplayView18setBackgroundColorERK9SkinColorf", 0u, 1u),
    IC_SYM_ENTRY(DisplayView_setBackgroundOpacity, "_ZN11DisplayView20setBackgroundOpacityEf", 0u, 1u),
    IC_SYM_ENTRY(DisplayView_setUseLayer, "_ZN11DisplayView11setUseLayerEbb", 0u, 1u),
    IC_SYM_ENTRY(DisplayView_viewName, "_ZN11DisplayView8viewNameEv", 0u, 1u),

    IC_SYM_ENTRY(ImageView_setImageQString, "_ZN9ImageView8setImageERK7QStringNS_14ResizeBehaviorE", 0u, 1u),
    IC_SYM_ENTRY(ImageView_setImageNineSlice, "_ZN9ImageView17setImageNineSliceERK7QStringiii", 0u, 1u),

    IC_SYM_ENTRY(LabelView_setText, "_ZN9LabelView7setTextE7QString", 0u, 1u),
    IC_SYM_ENTRY(LabelView_setColor, "_ZN9LabelView8setColorERK9SkinColorb", 0u, 1u),
    IC_SYM_ENTRY(LabelView_setFontSize, "_ZN9LabelView11setFontSizeEib", 0u, 1u),
    IC_SYM_ENTRY(LabelView_setAlignmentFlags, "_ZN9LabelView17setAlignmentFlagsEi", 0u, 1u),
    IC_SYM_ENTRY(LabelView_setStyle, "_ZN9LabelView8setStyleERK5Styleb", 0u, 1u),

    IC_SYM_ENTRY(Style_ctor, "_ZN5StyleC1Ev", 0u, 1u),
    IC_SYM_ENTRY(Style_ctor_qstr, "_ZN5StyleC1ERK7QString", 0u, 1u),
    IC_SYM_ENTRY(Style_dtor, "_ZN5StyleD1Ev", 0u, 1u),
    IC_SYM_ENTRY(SkinColor_ctor_qcolor, "_ZN9SkinColorC1ERK6QColor", 0u, 1u),
    IC_SYM_ENTRY(SkinColor_dtor, "_ZN9SkinColorD1Ev", 0u, 1u),

    IC_SYM_ENTRY(QObject_ctor, "_ZN7QObjectC2EPS_", 0u, 1u),
    IC_SYM_ENTRY(QObject_dtor, "_ZN7QObjectD2Ev", 0u, 1u),
    IC_SYM_ENTRY(QObject_qt_metacall, "_ZN7QObject11qt_metacallEN11QMetaObject4CallEiPPv", 0u, 1u),
    IC_SYM_ENTRY(QObject_staticMetaObject, "_ZN7QObject16staticMetaObjectE", 0u, 1u),
    IC_SYM_ENTRY(QObject_vtable, "_ZTV7QObject", 0u, 1u),

    IC_SYM_ENTRY(QObject_connect, "_ZN7QObject7connectEPKS_PKcS1_S3_N2Qt14ConnectionTypeE", 0u, 1u),
    IC_SYM_ENTRY(QObject_disconnect, "_ZN7QObject10disconnectEPKS_PKcS1_S3_", 0u, 1u),

    IC_SYM_ENTRY(QTimer_ctor, "_ZN6QTimerC1EP7QObject", 0u, 1u),
    IC_SYM_ENTRY(QTimer_dtor, "_ZN6QTimerD1Ev", 0u, 1u),
    IC_SYM_ENTRY(QTimer_start, "_ZN6QTimer5startEi", 0u, 1u),
    IC_SYM_ENTRY(QTimer_stop, "_ZN6QTimer4stopEv", 0u, 1u),
    IC_SYM_ENTRY(QTimer_singleShot, "_ZN6QTimer10singleShotEiP7QObjectPKc", 0u, 1u),

    IC_SYM_ENTRY(QSocketNotifier_ctor, "_ZN15QSocketNotifierC1EiNS_4TypeEP7QObject", 0u, 1u),
    IC_SYM_ENTRY(QSocketNotifier_dtor, "_ZN15QSocketNotifierD1Ev", 0u, 1u),
    IC_SYM_ENTRY(QSocketNotifier_setEnabled, "_ZN15QSocketNotifier10setEnabledEb", 0u, 1u),

    IC_SYM_ENTRY(QString_fromUtf8, "_ZN7QString8fromUtf8EPKci", 0u, 1u),
    IC_SYM_ENTRY(QString_ctor, "_ZN7QStringC1Ev", 0u, 1u),
    IC_SYM_ENTRY(QString_dtor, "_ZN7QStringD1Ev", 0u, 1u),
    IC_SYM_ENTRY(QString_toUtf8, "_ZNK7QString6toUtf8Ev", 0u, 1u),
    IC_SYM_ENTRY(QByteArray_dtor, "_ZN10QByteArrayD1Ev", 0u, 1u),
    IC_SYM_ENTRY(QByteArray_data, "_ZN10QByteArray4dataEv", 0u, 1u),

    IC_SYM_ENTRY(QListData_size, "_ZNK9QListData4sizeEv", 0u, 1u),
    IC_SYM_ENTRY(QListData_at, "_ZNK9QListData2atEi", 0u, 1u),

    IC_SYM_ENTRY(QImage_ctor_cstr, "_ZN6QImageC1EPKcS1_", 0u, 1u),
    IC_SYM_ENTRY(QImage_dtor, "_ZN6QImageD1Ev", 0u, 1u),
    IC_SYM_ENTRY(QImage_isNull, "_ZNK6QImage6isNullEv", 0u, 1u),
    IC_SYM_ENTRY(QImage_width, "_ZNK6QImage5widthEv", 0u, 1u),
    IC_SYM_ENTRY(QImage_height, "_ZNK6QImage6heightEv", 0u, 1u),
    IC_SYM_ENTRY(QPainter_drawImage_pointf, "_ZN8QPainter9drawImageERK7QPointFRK6QImage", 0u, 1u),

    IC_SYM_ENTRY(QColor_ctor_rgba, "_ZN6QColorC1Ej", 0u, 1u),
    IC_SYM_ENTRY(QColor_setRgba, "_ZN6QColor7setRgbaEj", 0u, 1u),
    IC_SYM_ENTRY(QColor_setNamedColor, "_ZN6QColor13setNamedColorERK7QString", 0u, 1u)
};

extern "C" const IcSymSpec *ic_syms_table(size_t *out_count) {
    if (out_count != NULL) {
        *out_count = sizeof(kIcSymTable) / sizeof(kIcSymTable[0]);
    }
    return kIcSymTable;
}

extern "C" int ic_syms_resolve(IcSyms *out, const char **missing_name) {
    if (out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (missing_name != NULL) {
        *missing_name = NULL;
    }

    const size_t n = sizeof(kIcSymTable) / sizeof(kIcSymTable[0]);
    for (size_t i = 0; i < n; ++i) {
        void *handle = kIcSymTable[i].use_rtld_next ? RTLD_NEXT : RTLD_DEFAULT;
        void *sym = dlsym(handle, kIcSymTable[i].mangled);
        if (sym == NULL && kIcSymTable[i].required) {
            if (missing_name != NULL) {
                *missing_name = kIcSymTable[i].mangled;
            }
            fprintf(stderr, "[speedcam_ic] fail-closed: missing symbol %s\n",
                    kIcSymTable[i].mangled);
            memset(out, 0, sizeof(*out));
            return -1;
        }
        void **slot = reinterpret_cast<void **>(
            reinterpret_cast<unsigned char *>(out) + kIcSymTable[i].offset);
        *slot = sym;
    }
    return 0;
}
