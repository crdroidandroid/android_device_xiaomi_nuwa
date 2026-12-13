#
# Copyright (C) 2025 The LineageOS Project
#
# SPDX-License-Identifier: Apache-2.0
#

# Inherit from xiaomi sm8550-common
$(call inherit-product, device/xiaomi/sm8550-common/common.mk)

# Inherit from the proprietary version
$(call inherit-product, vendor/xiaomi/nuwa/nuwa-vendor.mk)

# Camera
$(call inherit-product-if-exists, device/xiaomi/nuwa-miuicamera/device.mk)

PRODUCT_COPY_FILES += \
    vendor/xiaomi/nuwa/proprietary/odm/lib64/camera/com.qti.tuned.nuwa_sunny_ov32c_front_global_crisp.bin:$(TARGET_COPY_OUT_ODM)/lib64/camera/com.qti.tuned.nuwa_sunny_ov32c_front_global_crisp.bin

# Media profiles
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/config/media_profiles_nuwa.xml:$(TARGET_COPY_OUT_ODM)/etc/media_profiles_nuwa.xml

# BCR
$(call inherit-product-if-exists, vendor/bcr/bcr.mk)

# DSP Volume Synchronizer
PRODUCT_PACKAGES += \
    DSPVolumeSynchronizer
    
# Face unlock
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.biometrics.face.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.biometrics.face.xml

# IFAAService
PRODUCT_PACKAGES += \
    IFAAService

# Powershare
$(call soong_config_set,lineage_powershare,powershare_path,/sys/class/qcom-battery/reverse_chg_mode)

# Touchscreen
PRODUCT_PACKAGES += \
    vendor.lineage.touch-service.xiaomi

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.touchscreen.multitouch.jazzhand.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.touchscreen.multitouch.jazzhand.xml

# Init
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/init/init.nuwa.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/init.nuwa.rc \

# Euicc
PRODUCT_PACKAGES += \
    XiaomiEuicc

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.telephony.euicc.xml:$(TARGET_COPY_OUT_PRODUCT)/etc/permissions/android.hardware.telephony.euicc.xml

# Display
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/display/displayconfig.xml:$(TARGET_COPY_OUT_VENDOR)/etc/displayconfig/display_id_4630947134992368259.xml \
    $(LOCAL_PATH)/configs/display/sdm_display_resolution_extn.xml:$(TARGET_COPY_OUT_VENDOR)/etc/display/sdm_display_resolution_extn.xml

# Overlay
PRODUCT_PACKAGES += \
    SettingsProviderResNuwa \
    ApertureOverlayNuwa \
    FrameworkResOverlayNuwa \
    SettingsOverlayNuwa \
    SystemUIOverlayNuwa \
    WifiResNuwa

# Sensors
PRODUCT_PACKAGES += \
    als-compensation \
    sensors.xiaomi.v2

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/hals.conf:$(TARGET_COPY_OUT_ODM)/etc/sensors/hals.conf

# PowerShare
PRODUCT_PACKAGES += \
    vendor.lineage.powershare-service.default

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH)
