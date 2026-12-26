/*
 * The part of the programming interface of Mac OS that QemuMacDrivers uses
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Records of the Mac OS toolbox are aligned to 16 bits.
 */

#ifndef MACOS_H
#define MACOS_H

typedef unsigned char UInt8;
typedef signed char SInt8;
typedef unsigned short UInt16;
typedef short SInt16;
typedef unsigned int UInt32;
typedef int SInt32;
typedef unsigned char Boolean;
typedef unsigned char Str31[32];
typedef char *Ptr;
typedef void *LogicalAddress;
typedef UInt32 ByteCount;
typedef UInt32 OSType;
typedef SInt16 OSErr;
typedef SInt32 OSStatus;
typedef SInt32 Fixed;
typedef SInt32 Duration;

#define NULL    ((void *)0)
#define true    1
#define false   0

enum {
    noErr = 0,
    ioInProgress = 1,
    controlErr = -17,
    statusErr = -18,
    notOpenErr = -28,
    paramErr = -50,
};

#pragma pack(push, 2)

typedef struct { UInt32 hi, lo; } AbsoluteTime;
typedef struct { SInt16 top, left, bottom, right; } Rect;
typedef struct { SInt16 v, h; } Point;
typedef struct { UInt16 red, green, blue; } RGBColor;
typedef struct { SInt16 value; RGBColor rgb; } ColorSpec;
typedef struct { UInt8 majorRev, minorAndBugRev, stage, nonRelRev; } NumVersion;

/* Name Registry */

typedef struct { UInt32 contents[4]; } RegEntryID, *RegEntryIDPtr;
typedef char RegPropertyName, *RegPropertyNamePtr;
typedef void RegPropertyValue;
typedef UInt32 RegPropertyValueSize;

OSStatus RegistryEntryIDInit(RegEntryID *id);
OSStatus RegistryEntryIDCopy(const RegEntryID *from, RegEntryID *to);
OSStatus RegistryEntryIDDispose(RegEntryID *id);
OSStatus RegistryPropertyGetSize(const RegEntryID *id,
                                 const RegPropertyName *name,
                                 RegPropertyValueSize *size);
OSStatus RegistryPropertyGet(const RegEntryID *id, const RegPropertyName *name,
                             void *value, RegPropertyValueSize *size);

/* Description of the driver */

typedef struct {
    OSType driverDescSignature;
    UInt32 driverDescVersion;
    struct {
        Str31 nameInfoStr;
        NumVersion version;
    } driverType;
    struct {
        UInt32 driverRuntime;
        Str31 driverName;
        UInt32 driverDescReserved[8];
    } driverOSRuntimeInfo;
    struct {
        UInt32 nServices;
        struct {
            OSType serviceCategory;
            OSType serviceType;
            NumVersion serviceVersion;
        } service[1];
    } driverServices;
} DriverDescription;

enum {
    kTheDescriptionSignature = 'mtej',
    kInitialDriverDescriptor = 0,
    kDriverIsLoadedUponDiscovery = 1 << 0,
    kDriverIsOpenedUponLoad = 1 << 1,
    kDriverIsUnderExpertControl = 1 << 2,
    kDriverIsConcurrent = 1 << 3,
    kDriverQueuesIOPB = 1 << 4,
    kServiceCategoryNdrvDriver = 'ndrv',
    kNdrvTypeIsVideo = 'vido',
};

/* Commands to the driver */

typedef SInt16 DriverRefNum;
typedef UInt32 AddressSpaceID;
typedef UInt32 IOCommandID;
typedef UInt32 IOCommandCode;
typedef UInt32 IOCommandKind;

enum {
    kOpenCommand,
    kCloseCommand,
    kReadCommand,
    kWriteCommand,
    kControlCommand,
    kStatusCommand,
    kKillIOCommand,
    kInitializeCommand,
    kFinalizeCommand,
    kReplaceCommand,
    kSupersededCommand,
};

enum {
    kSynchronousIOCommandKind = 1,
    kAsynchronousIOCommandKind = 2,
    kImmediateIOCommandKind = 4,
};

typedef struct {
    DriverRefNum refNum;
    RegEntryID deviceEntry;
} DriverInitInfo, *DriverInitInfoPtr,
  DriverReplaceInfo, *DriverReplaceInfoPtr,
  DriverFinalInfo, *DriverFinalInfoPtr,
  DriverSupersededInfo, *DriverSupersededInfoPtr;

#define PARAM_BLOCK_HEADER  \
    void *qLink;            \
    SInt16 qType;           \
    SInt16 ioTrap;          \
    Ptr ioCmdAddr;          \
    void *ioCompletion;     \
    OSErr ioResult;         \
    void *ioNamePtr;        \
    SInt16 ioVRefNum;       \
    SInt16 ioCRefNum;       \
    SInt16 csCode

typedef struct {
    PARAM_BLOCK_HEADER;
    SInt16 csParam[11];
} CntrlParam, *ParmBlkPtr;

typedef struct {
    PARAM_BLOCK_HEADER;
    OSType driverGestaltSelector;
    UInt32 driverGestaltResponse;
} DriverGestaltParam;

typedef union {
    DriverInitInfoPtr initialInfo;
    DriverFinalInfoPtr finalInfo;
    DriverReplaceInfoPtr replaceInfo;
    DriverSupersededInfoPtr supersededInfo;
    ParmBlkPtr pb;
} IOCommandContents;

enum {
    kDriverGestaltCode = 43,
    kdgVersion = 'vers',
    kdgDeviceType = 'devt',
    kdgInterface = 'intf',
    kdgSync = 'sync',
    kdgSupportsSwitching = 'lpwr',
    kdgSupportsPowerCtl = 'psup',
};

OSStatus IOCommandIsComplete(IOCommandID id, OSErr result);

/* Services for drivers */

typedef struct { UInt32 setID; UInt32 member; } InterruptSetMember;
typedef SInt32 InterruptMemberNumber;
typedef void *InterruptHandler;
typedef void (*InterruptEnabler)(InterruptSetMember member, void *refCon);
typedef Boolean (*InterruptDisabler)(InterruptSetMember member, void *refCon);
typedef InterruptSetMember ISTProperty[3];
typedef void *TimerID;
typedef OSStatus (*SecondaryInterruptHandler2)(void *p1, void *p2);

#define kISTPropertyName "driver-ist"

enum { kISTChipInterruptSource = 0 };

void *PoolAllocateResident(ByteCount size, Boolean clear);
OSStatus PoolDeallocate(void *p);
void SynchronizeIO(void);
void BlockZero(void *p, ByteCount size);
AbsoluteTime UpTime(void);
AbsoluteTime AddDurationToAbsolute(Duration duration, AbsoluteTime time);
OSStatus SetInterruptTimer(const AbsoluteTime *time,
                           SecondaryInterruptHandler2 handler, void *p1,
                           TimerID *id);
OSStatus CancelTimer(TimerID id, AbsoluteTime *remaining);
OSStatus GetInterruptFunctions(UInt32 set, UInt32 member, void **refCon,
                               InterruptHandler *handler,
                               InterruptEnabler *enable,
                               InterruptDisabler *disable);
OSStatus InstallInterruptFunctions(UInt32 set, UInt32 member, void *refCon,
                                   InterruptHandler handler,
                                   InterruptEnabler enable,
                                   InterruptDisabler disable);

#define EndianSwap16Bit(x)  __builtin_bswap16(x)
#define EndianSwap32Bit(x)  __builtin_bswap32(x)

/* PCI */

typedef UInt8 PCIRegisterNumber;

typedef struct PCIAssignedAddress {
    UInt8 addressSpaceFlags, busNumber, deviceFunctionNumber, registerNumber;
    struct { UInt32 hi, lo; } address, size;
} PCIAssignedAddress;

enum { kPCIConfigSpace, kPCIIOSpace };

#define kPCIAssignedAddressProperty "assigned-addresses"
#define kAAPLDeviceLogicalAddress   "AAPL,address"
#define GetPCIAddressSpaceType(a)   ((a)->addressSpaceFlags & 3)
#define GetPCIRegisterNumber(a)     ((a)->registerNumber)

OSStatus ExpMgrConfigReadWord(RegEntryID *id, LogicalAddress reg,
                              UInt16 *value);
OSStatus ExpMgrConfigWriteWord(RegEntryID *id, LogicalAddress reg,
                               UInt16 value);

/* Video drivers */

typedef void *InterruptServiceIDType;

enum { kVBLInterruptServiceType = 'vbl ' };

OSErr VSLNewInterruptService(RegEntryID *id, OSType type,
                             InterruptServiceIDType *service);
OSErr VSLDisposeInterruptService(InterruptServiceIDType service);
OSErr VSLDoInterruptService(InterruptServiceIDType service);

enum {
    cscReset = 0,
    cscKillIO = 1,
    cscSetMode = 2,
    cscSetEntries = 3,
    cscSetGamma = 4,
    cscGrayPage = 5,
    cscSetGray = 6,
    cscSetInterrupt = 7,
    cscDirectSetEntries = 8,
    cscSetDefaultMode = 9,
    cscSwitchMode = 10,
    cscSetSync = 11,
    cscSavePreferredConfiguration = 16,
    cscSetHardwareCursor = 22,
    cscDrawHardwareCursor = 23,
    cscSetPowerState = 25,
};

enum {
    cscGetMode = 2,
    cscGetEntries = 3,
    cscGetPages = 4,
    cscGetBaseAddr = 5,
    cscGetGray = 6,
    cscGetInterrupt = 7,
    cscGetGamma = 8,
    cscGetDefaultMode = 9,
    cscGetCurMode = 10,
    cscGetSync = 11,
    cscGetConnection = 12,
    cscGetModeTiming = 13,
    cscGetPreferredConfiguration = 16,
    cscGetNextResolution = 17,
    cscGetVideoParameters = 18,
    cscGetGammaInfoList = 20,
    cscRetrieveGammaTable = 21,
    cscSupportsHardwareCursor = 22,
    cscGetHardwareCursorDrawState = 23,
    cscGetPowerState = 25,
    cscGetClutBehavior = 29,
};

enum { kSetClutAtSetEntries = 0 };
enum { kDepthMode1 = 128, kDepthMode2, kDepthMode3 };
enum { clutType = 0, directType = 2 };
enum { kVGAConnect = 10 };
enum { kUncertainConnection = 5, kTaggingInfoNonStandard = 6 };
enum { kModeValid = 0, kModeSafe = 1, kModeDefault = 2 };
enum { kDeclROMtables = 'decl', timingVESA_640x480_60hz = 150 };

enum {
    kDisableHorizontalSyncBit = 0,
    kDisableVerticalSyncBit = 1,
    kDisableCompositeSyncBit = 2,
    kNoSeparateSyncControlBit = 6,
    kDPMSSyncMask = 7,
};

#define kDisplayModeIDCurrent               0
#define kDisplayModeIDNoMoreResolutions     0xfffffffd
#define kDisplayModeIDFindFirstResolution   0xfffffffe

typedef struct {
    UInt32 vpBaseOffset;
    SInt16 vpRowBytes;
    Rect vpBounds;
    SInt16 vpVersion;
    SInt16 vpPackType;
    UInt32 vpPackSize;
    Fixed vpHRes;
    Fixed vpVRes;
    SInt16 vpPixelType;
    SInt16 vpPixelSize;
    SInt16 vpCmpCount;
    SInt16 vpCmpSize;
    UInt32 vpPlaneBytes;
} VPBlock;

typedef struct {
    UInt16 csMode;
    UInt32 csData;
    SInt16 csPage;
    Ptr csBaseAddr;
} VDPageInfo;

typedef struct {
    UInt16 csMode;
    UInt32 csData;
    UInt16 csPage;
    Ptr csBaseAddr;
    UInt32 csReserved;
} VDSwitchInfoRec;

typedef struct {
    UInt32 csPreviousDisplayModeID;
    UInt32 csDisplayModeID;
    UInt32 csHorizontalPixels;
    UInt32 csVerticalLines;
    Fixed csRefreshRate;
    UInt16 csMaxDepthMode;
    UInt32 csResolutionFlags;
    UInt32 csReserved;
} VDResolutionInfoRec;

typedef struct {
    UInt32 csDisplayModeID;
    UInt16 csDepthMode;
    VPBlock *csVPBlockPtr;
    UInt32 csPageCount;
    UInt32 csDeviceType;
    UInt32 csDepthFlags;
} VDVideoParametersInfoRec;

typedef struct {
    UInt32 csTimingMode;
    UInt32 csTimingReserved;
    UInt32 csTimingFormat;
    UInt32 csTimingData;
    UInt32 csTimingFlags;
} VDTimingInfoRec;

typedef struct {
    UInt16 csDisplayType;
    UInt8 csConnectTaggedType;
    UInt8 csConnectTaggedData;
    UInt32 csConnectFlags;
    UInt32 csDisplayComponent;
    UInt32 csConnectReserved;
} VDDisplayConnectInfoRec;

typedef struct {
    ColorSpec *csTable;
    SInt16 csStart;
    SInt16 csCount;
} VDSetEntryRecord;

typedef struct { Ptr csGTable; } VDGammaRecord;
typedef struct { Boolean csMode; SInt8 filler; } VDGrayRecord;
typedef struct { SInt8 csMode; SInt8 filler; } VDFlagRecord;
typedef struct { UInt8 csMode; UInt8 csFlags; } VDSyncInfoRec;
typedef UInt32 *VDClutBehaviorPtr;

typedef struct {
    UInt32 csSupportsHardwareCursor;
    UInt32 csReserved1;
    UInt32 csReserved2;
} VDSupportsHardwareCursorRec;

typedef struct {
    void *csCursorRef;
    UInt32 csReserved1;
    UInt32 csReserved2;
} VDSetHardwareCursorRec;

typedef struct {
    SInt32 csCursorX;
    SInt32 csCursorY;
    UInt32 csCursorVisible;
    UInt32 csReserved1;
    UInt32 csReserved2;
} VDDrawHardwareCursorRec;

typedef struct {
    SInt32 csCursorX;
    SInt32 csCursorY;
    UInt32 csCursorVisible;
    UInt32 csCursorSet;
    UInt32 csReserved1;
    UInt32 csReserved2;
} VDHardwareCursorDrawStateRec;

/* What a hardware cursor looks like, and the cursor of the guest as one */

enum {
    kHardwareCursorDescriptorMajorVersion = 1,
    kHardwareCursorDescriptorMinorVersion = 0,
    kHardwareCursorInfoMajorVersion = 1,
    kHardwareCursorInfoMinorVersion = 0,
};

enum { kTransparentEncoding, kInvertingEncoding };
enum {
    kTransparentEncodedPixel = 1 << (kTransparentEncoding << 1),
    kInvertingEncodedPixel = 1 << (kInvertingEncoding << 1),
};

typedef struct CursorColorTable *CTabPtr;

typedef struct {
    UInt16 majorVersion;
    UInt16 minorVersion;
    UInt32 height;
    UInt32 width;
    UInt32 bitDepth;
    UInt32 maskBitDepth;
    UInt32 numColors;
    UInt32 *colorEncodings;
    UInt32 flags;
    UInt32 supportedSpecialEncodings;
    UInt32 specialEncodings[16];
} HardwareCursorDescriptorRec;

typedef struct {
    UInt16 majorVersion;
    UInt16 minorVersion;
    UInt32 cursorHeight;
    UInt32 cursorWidth;
    CTabPtr colorMap;
    Ptr hardwareCursor;
    UInt32 reserved[6];
} HardwareCursorInfoRec;

Boolean VSLPrepareCursorForHardwareCursor(void *cursor,
                                          HardwareCursorDescriptorRec *desc,
                                          HardwareCursorInfoRec *info);

/* the driver does not look into these */
typedef void VDGetGammaListRec, VDRetrieveGammaRec, VDPowerStateRec;

#pragma pack(pop)

#endif
