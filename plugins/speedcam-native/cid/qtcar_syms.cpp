#include "qtcar_syms.h"

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    const char *mangled;
    size_t field_offset;
    bool use_next;
} ScSymEntry;

#define SC_SYM_ENTRY(field, name, next_flag) \
    { (name), offsetof(ScQtSyms, field), (next_flag) }

static const ScSymEntry k_sym_entries[] = {
    /* QtCore */
    SC_SYM_ENTRY(QString_ctor_cstr, "_ZN7QStringC1EPKc", false),
    SC_SYM_ENTRY(QString_fromUtf8, "_ZN7QString8fromUtf8EPKci", false),
    SC_SYM_ENTRY(QString_dtor, "_ZN7QStringD1Ev", false),
    SC_SYM_ENTRY(QString_toUtf8, "_ZNK7QString6toUtf8Ev", false),
    SC_SYM_ENTRY(QByteArray_dtor, "_ZN10QByteArrayD1Ev", false),
    SC_SYM_ENTRY(QByteArray_data, "_ZN10QByteArray4dataEv", false),
    SC_SYM_ENTRY(QVariant_dtor, "_ZN8QVariantD1Ev", false),
    SC_SYM_ENTRY(QVariant_toDouble, "_ZNK8QVariant8toDoubleEPb", false),
    SC_SYM_ENTRY(QVariant_toBool, "_ZNK8QVariant6toBoolEv", false),
    SC_SYM_ENTRY(QVariant_toInt, "_ZNK8QVariant5toIntEPb", false),
    SC_SYM_ENTRY(QObject_ctor, "_ZN7QObjectC1EPS_", false),
    SC_SYM_ENTRY(QObject_dtor, "_ZN7QObjectD1Ev", false),
    SC_SYM_ENTRY(QObject_connect, "_ZN7QObject7connectEPKS_PKcS1_S3_N2Qt14ConnectionTypeE", false),
    SC_SYM_ENTRY(QTimer_ctor, "_ZN6QTimerC1EP7QObject", false),
    SC_SYM_ENTRY(QTimer_dtor, "_ZN6QTimerD1Ev", false),
    SC_SYM_ENTRY(QTimer_setInterval, "_ZN6QTimer11setIntervalEi", false),
    SC_SYM_ENTRY(QTimer_start, "_ZN6QTimer5startEv", false),
    SC_SYM_ENTRY(QTimer_stop, "_ZN6QTimer4stopEv", false),
    SC_SYM_ENTRY(QTimer_singleShot, "_ZN6QTimer10singleShotEiP7QObjectPKc", false),

    /* QtGui */
    SC_SYM_ENTRY(QPixmap_ctor, "_ZN7QPixmapC1Ev", false),
    SC_SYM_ENTRY(QPixmap_dtor, "_ZN7QPixmapD1Ev", false),
    SC_SYM_ENTRY(QPixmap_loadFromData, "_ZN7QPixmap12loadFromDataEPKhjPKc6QFlagsIN2Qt19ImageConversionFlagEE", false),
    SC_SYM_ENTRY(QImage_ctor_cstr, "_ZN6QImageC1EPKcS1_", false),
    SC_SYM_ENTRY(QImage_dtor, "_ZN6QImageD1Ev", false),
    SC_SYM_ENTRY(QImage_isNull, "_ZNK6QImage6isNullEv", false),
    SC_SYM_ENTRY(QImage_width, "_ZNK6QImage5widthEv", false),
    SC_SYM_ENTRY(QImage_height, "_ZNK6QImage6heightEv", false),
    SC_SYM_ENTRY(QPainter_drawImage_pointf, "_ZN8QPainter9drawImageERK7QPointFRK6QImage", false),
    SC_SYM_ENTRY(QPainter_fillRect_color, "_ZN8QPainter8fillRectEiiiiN2Qt11GlobalColorE", false),
    SC_SYM_ENTRY(QColor_ctor_rgb, "_ZN6QColorC1Ej", false),
    SC_SYM_ENTRY(QColor_setRgba, "_ZN6QColor7setRgbaEj", false),

    /* QtCarUtils */
    SC_SYM_ENTRY(QObjectInspector_getObjectFromName, "_ZN16QObjectInspector17getObjectFromNameERK7QString", false),
    SC_SYM_ENTRY(DataValueManager_instance, "_ZN16DataValueManager8instanceEv", false),
    SC_SYM_ENTRY(DataValueManager_findValue, "_ZN16DataValueManager9findValueERK7QString", false),
    SC_SYM_ENTRY(DataValue_isValid, "_ZNK9DataValue7isValidEv", false),
    SC_SYM_ENTRY(DataValue_toString, "_ZNK9DataValue8toStringEv", false),
    SC_SYM_ENTRY(RealDataValue_variant, "_ZNK14TypedDataValueI20DataValueNumericDataIdLN8QVariant4TypeE6EXadL_ZNKS1_8toDoubleEPbEEEE7variantEv", false),
    SC_SYM_ENTRY(LocationCoordinate_ctor_dd, "_ZN18LocationCoordinateC1Edd", false),
    SC_SYM_ENTRY(LocationCoordinate_dtor, "_ZN18LocationCoordinateD1Ev", false),

    /* QtCarUIFramework */
    SC_SYM_ENTRY(Style_ctor_qstr, "_ZN5StyleC1ERK7QString", false),
    SC_SYM_ENTRY(Style_dtor, "_ZN5StyleD1Ev", false),
    SC_SYM_ENTRY(SkinColor_ctor_cstr, "_ZN9SkinColorC1EPKc", false),
    SC_SYM_ENTRY(SkinColor_ctor_qcolor, "_ZN9SkinColorC1ERK6QColor", false),
    SC_SYM_ENTRY(SkinColor_dtor, "_ZN9SkinColorD1Ev", false),
    SC_SYM_ENTRY(ViewFactory_createContainer, "_ZN11ViewFactory15createContainerEP11DisplayViewRK5Style", false),
    SC_SYM_ENTRY(ViewFactory_setupContainer, "_ZN11ViewFactory14setupContainerEP11DisplayViewRK5Style", false),
    SC_SYM_ENTRY(ViewFactory_createImage, "_ZN11ViewFactory11createImageEP11DisplayViewP12DisplayImageRK5Style", false),
    SC_SYM_ENTRY(ViewFactory_createLabel, "_ZN11ViewFactory11createLabelEP11DisplayViewRK7QStringRK5Style", false),
    SC_SYM_ENTRY(ConstructObj_TouchableDisplayView, "_Z12ConstructObjI20TouchableDisplayViewEP11DisplayViewS2_", false),
    SC_SYM_ENTRY(DisplayView_raise, "_ZN11DisplayView5raiseEPS_", false),
    SC_SYM_ENTRY(DisplayView_show, "_ZN11DisplayView4showEb", false),
    SC_SYM_ENTRY(DisplayView_moveTo, "_ZN11DisplayView6moveToEiifN17InterpolatedValue8EaseTypeEf", false),
    SC_SYM_ENTRY(DisplayView_resizeTo, "_ZN11DisplayView8resizeToEiifN17InterpolatedValue8EaseTypeEf", false),
    SC_SYM_ENTRY(DisplayView_setBackgroundColor, "_ZN11DisplayView18setBackgroundColorERK9SkinColorf", false),
    SC_SYM_ENTRY(DisplayView_setTouchBehavior, "_ZN11DisplayView16setTouchBehaviorENS_13TouchBehaviorEb", false),
    SC_SYM_ENTRY(DisplayView_enable, "_ZN11DisplayView6enableEbb", false),
    SC_SYM_ENTRY(DisplayView_setUseLayer, "_ZN11DisplayView11setUseLayerEbb", false),
    SC_SYM_ENTRY(DisplayView_relativePositionRect, "_ZNK11DisplayView20relativePositionRectEPS_", false),
    SC_SYM_ENTRY(DisplayView_isVisible, "_ZN11DisplayView9isVisibleEPS_", false),
    SC_SYM_ENTRY(DisplayView_viewName, "_ZN11DisplayView8viewNameEv", false),
    SC_SYM_ENTRY(DisplayView_update, "_ZN11DisplayView6updateEv", false),
    SC_SYM_ENTRY(ImageView_setImage_pixmap, "_ZN9ImageView8setImageERK7QPixmap", false),
    SC_SYM_ENTRY(ImageView_setImage_scaled, "_ZN9ImageView8setImageERK7QPixmapNS_14ResizeBehaviorE", false),
    SC_SYM_ENTRY(ImageView_setImage_qstr, "_ZN9ImageView8setImageERK7QStringNS_14ResizeBehaviorE", false),
    SC_SYM_ENTRY(LabelView_setText, "_ZN9LabelView7setTextE7QString", false),
    SC_SYM_ENTRY(LabelView_setColor, "_ZN9LabelView8setColorERK9SkinColorb", false),
    SC_SYM_ENTRY(LabelView_setStyle, "_ZN9LabelView8setStyleERK5Styleb", false),
    SC_SYM_ENTRY(VehicleUtils_rightHandDrive, "_ZN12VehicleUtils14rightHandDriveEv", false),
    SC_SYM_ENTRY(MapTransform_ctor, "_ZN10NativeMaps12MapTransformC1Ev", false),
    SC_SYM_ENTRY(MapTransform_copy_ctor, "_ZN10NativeMaps12MapTransformC1ERKS0_", false),
    SC_SYM_ENTRY(MapTransform_assign, "_ZN10NativeMaps12MapTransformaSERKS0_", false),
    SC_SYM_ENTRY(MapTransform_dtor, "_ZN10NativeMaps12MapTransformD1Ev", false),
    SC_SYM_ENTRY(MapTransform_projectedViewPixelsFromLatLng, "_ZNK10NativeMaps12MapTransform29projectedViewPixelsFromLatLngERK18LocationCoordinate", false),
    SC_SYM_ENTRY(Audio_proxy, "_ZN5Audio5proxyEv", false),
    SC_SYM_ENTRY(Audio_asyncAddChime, "_ZN5Audio13asyncAddChimeERKNS_13AudioAnnounceERKiS4_RK7QStringS4_RKfS9_S4_S4_S4_S4_Pvb", false),
    SC_SYM_ENTRY(Audio_asyncPlayChime, "_ZN5Audio14asyncPlayChimeERKNS_13AudioAnnounceERKiS4_S4_Pvb", false),
    SC_SYM_ENTRY(Audio_asyncPlaySpeedAssistWarningChime, "_ZN5Audio32asyncPlaySpeedAssistWarningChimeERKiPvb", false),

    /* QtCarGUI */
    SC_SYM_ENTRY(CenterDisplay_create, "_ZN13CenterDisplay6createEii", true),
    SC_SYM_ENTRY(CenterDisplay_playAudioChime, "_ZN13CenterDisplay14playAudioChimeEN5Audio17UserFeedbackSoundEbfNS0_9AudioZoneEi", false),
    SC_SYM_ENTRY(NativeMapView_displayView, "_ZN10NativeMaps13NativeMapView11displayViewEv", false),
    SC_SYM_ENTRY(NativeMapView_updateMapTransform, "_ZN10NativeMaps13NativeMapView18updateMapTransformERKNS_12MapTransformEb", true),
    SC_SYM_ENTRY(NativeMapView_screenLocation_thunk, "_ZThn1064_NK10NativeMaps13NativeMapView14screenLocationERK18LocationCoordinate", false),
    SC_SYM_ENTRY(MapMarkerManager_draw, "_ZN16MapMarkerManager4drawER8QPainter", true),
    SC_SYM_ENTRY(RouteLineModel_setRouteLine, "_ZN10NativeMaps14RouteLineModel12setRouteLineEiiRK5QListI18LocationCoordinateEb", true),
    SC_SYM_ENTRY(RouteLineModel_clearData, "_ZN10NativeMaps14RouteLineModel9clearDataEv", true)
};

static const char *k_required_names[sizeof(k_sym_entries) / sizeof(k_sym_entries[0])];

static void *default_dlsym_lookup(const char *mangled, bool use_next)
{
    return dlsym(use_next ? RTLD_NEXT : RTLD_DEFAULT, mangled);
}

bool qtcar_syms_resolve_with(ScQtSyms *out, ScSymLookupFn lookup_fn)
{
    size_t i;
    const size_t n = sizeof(k_sym_entries) / sizeof(k_sym_entries[0]);

    if (out == NULL || lookup_fn == NULL) {
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->total_count = n;
    out->syms_ok = true;

    for (i = 0; i < n; ++i) {
        void *addr = lookup_fn(k_sym_entries[i].mangled, k_sym_entries[i].use_next);
        if (addr == NULL) {
            if (out->first_missing_sym == NULL) {
                out->first_missing_sym = k_sym_entries[i].mangled;
                fprintf(stderr,
                        "[speedcam_cid] FATAL: missing QtCar symbol '%s' — failing closed (UI/hooks disabled)\n",
                        k_sym_entries[i].mangled);
            }
            out->syms_ok = false;
        } else {
            void **slot = (void **)((uint8_t *)out + k_sym_entries[i].field_offset);
            *slot = addr;
            out->resolved_count++;
        }
    }

    if (!out->syms_ok) {
        /* Fail closed: clear function pointers so no partial dispatch occurs */
        const char *missing = out->first_missing_sym;
        size_t resolved = out->resolved_count;
        memset(out, 0, sizeof(*out));
        out->syms_ok = false;
        out->first_missing_sym = missing;
        out->resolved_count = resolved;
        out->total_count = n;
        return false;
    }
    return true;
}

bool qtcar_syms_resolve(ScQtSyms *out)
{
    return qtcar_syms_resolve_with(out, default_dlsym_lookup);
}

const char *const *qtcar_syms_required_names(size_t *out_count)
{
    size_t i;
    const size_t n = sizeof(k_sym_entries) / sizeof(k_sym_entries[0]);
    for (i = 0; i < n; ++i) {
        k_required_names[i] = k_sym_entries[i].mangled;
    }
    if (out_count != NULL) {
        *out_count = n;
    }
    return k_required_names;
}
