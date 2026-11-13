/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#include "QcBcc.h"
#include <Library/BootLinux.h>
#include "opendice-util.h"

#include <Library/DeviceInfo.h>
#include <LinuxLoaderLib.h>
#include <dice/android.h>
#include <dice/cbor_reader.h>
#include <dice/cbor_writer.h>
#include <dice/ops.h>
#include <dice/ops/trait/cose.h>
#include <dice/utils.h>

#include "SmciInvokeUtils.h"
#include "CRkpBCC.h"
#include "IRkpBCC.h"
#include <Protocol/EFIScm.h>

/* Max size of COSE_Sign1 including payload. */
#define BCC_MAX_CERTIFICATE_SIZE 512

/*
 * Size of a BCC artifacts handed over from root (without Bcc) is:
 * CBOR tags + Two CDIs = 71
 */
#define BCC_ARTIFACTS_WO_BCC_TOTAL_SIZE 71

/* Actual Size of BCC Configuration Descriptor field */
#define BCC_CONFIG_DESCRIPTOR_TOTAL_SIZE 200

/* DICE certificate and Android config descriptor labels. */
#define DICE_CERT_CONFIG_DESCRIPTOR_LABEL       (-4670548)
#define DICE_ANDROID_CONFIG_COMPONENT_INSTANCE_NAME_LABEL (-70007)
#define DICE_ANDROID_CONFIG_SDV_BOOT_MODE_LABEL (-71006)

/* Set of information required to derive DICE artifacts for the child node. */
typedef struct BccChildParams {
  UINT8 CodeHash[DICE_HASH_SIZE];      /* Code Hash */
  UINT8 AuthorityHash[DICE_HASH_SIZE]; /* Authority Hash */
  DiceAndroidConfigValues BccCfgDesc;  /* Bcc Config Descriptor */
} BccChildParams_t;

typedef struct BccRootState {
  /* Unique Device Secret */
  UINT8 Uds[DICE_CDI_SIZE]; /* Unique Device Secret */
  /* Public key of the key pair derived from a seed derived from Uds */
  UINT8 UdsPubKey[DICE_PUBLIC_KEY_BUFFER_SIZE];
  /* Secret with factory reset life time */
  UINT8 Frs[DICE_HIDDEN_SIZE];
  /* Device Mode */
  DiceMode Mode;
  /* Parameters of next stage/child Image */
  BccChildParams_t ChildImage;
} BccRoot_t;

/* Set of BCC artifacts (BCC Handover Format) passed on from one stage
   to the next */
typedef struct BCCArtifacts {
  UINT8 NextCDIAttest[DICE_CDI_SIZE];
  UINT8 NextCDISeal[DICE_CDI_SIZE];
  UINT8 NextBCC[BCC_MAX_CERTIFICATE_SIZE];
  size_t NextBCCSize;
} BCCArtifacts_t;

STATIC CONST INT64 KCdiAttestLabel = 1;
STATIC CONST INT64 KCdiSealLabel = 2;
STATIC Object AppClientObj = Object_NULL;
STATIC Object ClientEnvObj = Object_NULL;
STATIC QCOM_SCM_PROTOCOL *pQcomScmProtocol = NULL;
STATIC size_t NextBccEncodedCDIsSize = 0;

/* Data structure that holds details of root node and the parameters of
   the images that will be used to generated the final encoded BCC Artifacts */
static BccRoot_t BccRoot;

static DiceResult
GetSdvBootModeAndComponentInstanceNameFromHandover (
    const UINT8 *Handover, size_t HandoverSize, CHAR8 *SdvBootMode,
    size_t SdvBootModeSize, CHAR8 *ComponentInstanceName,
    size_t ComponentInstanceNameSize)
{
  const UINT8 *Cdi;
  const UINT8 *Chain;
  size_t ChainSize;
  struct CborIn In;
  size_t ChainItemCount;

  if (Handover == NULL || SdvBootMode == NULL || SdvBootModeSize == 0 ||
      ComponentInstanceName == NULL || ComponentInstanceNameSize == 0) {
    return kDiceResultInvalidInput;
  }

  /* Locate the DICE chain, then select its final certificate. */
  if (DiceAndroidHandoverParse (Handover, HandoverSize, &Cdi, &Cdi,
                                &Chain, &ChainSize) != kDiceResultOk ||
      Chain == NULL) {
    return kDiceResultInvalidInput;
  }

  CborInInit (Chain, ChainSize, &In);
  if (CborReadArray (&In, &ChainItemCount) != CBOR_READ_RESULT_OK ||
      ChainItemCount < 2 ||
      CborReadSkip (&In) != CBOR_READ_RESULT_OK) {
    return kDiceResultInvalidInput;
  }

  for (size_t ChainPos = 1; ChainPos < ChainItemCount; ++ChainPos) {
    size_t CertificateItemCount;
    size_t PayloadSize;
    const UINT8 *Payload;
    struct CborIn Certificate;
    size_t MapPairs;

    if (ChainPos != ChainItemCount - 1) {
      if (CborReadSkip (&In) != CBOR_READ_RESULT_OK) {
        return kDiceResultInvalidInput;
      }
      continue;
    }

    if (CborReadArray (&In, &CertificateItemCount) != CBOR_READ_RESULT_OK ||
        CertificateItemCount != 4 ||
        CborReadSkip (&In) != CBOR_READ_RESULT_OK ||
        CborReadSkip (&In) != CBOR_READ_RESULT_OK ||
        CborReadBstr (&In, &PayloadSize, &Payload) != CBOR_READ_RESULT_OK ||
        CborReadSkip (&In) != CBOR_READ_RESULT_OK) {
      return kDiceResultInvalidInput;
    }

    /* The COSE payload contains the certificate map. */
    CborInInit (Payload, PayloadSize, &Certificate);
    if (CborReadMap (&Certificate, &MapPairs) != CBOR_READ_RESULT_OK) {
      return kDiceResultInvalidInput;
    }

    for (size_t Pair = 0; Pair < MapPairs; ++Pair) {
      INT64 Label;
      size_t ConfigSize;
      const UINT8 *Config;
      struct CborIn ConfigIn;
      size_t ConfigPairs;

      if (CborReadInt (&Certificate, &Label) != CBOR_READ_RESULT_OK) {
        return kDiceResultInvalidInput;
      }
      if (Label != DICE_CERT_CONFIG_DESCRIPTOR_LABEL) {
        if (CborReadSkip (&Certificate) != CBOR_READ_RESULT_OK) {
          return kDiceResultInvalidInput;
        }
        continue;
      }

      if (CborReadBstr (&Certificate, &ConfigSize, &Config) !=
              CBOR_READ_RESULT_OK) {
        return kDiceResultInvalidInput;
      }
      /* The config descriptor map contains the SDV profile fields. */
      CborInInit (Config, ConfigSize, &ConfigIn);
      if (CborReadMap (&ConfigIn, &ConfigPairs) != CBOR_READ_RESULT_OK) {
        return kDiceResultInvalidInput;
      }
      for (size_t ConfigPair = 0; ConfigPair < ConfigPairs; ++ConfigPair) {
        size_t ValueSize;
        const char *Value;

        if (CborReadInt (&ConfigIn, &Label) != CBOR_READ_RESULT_OK) {
          return kDiceResultInvalidInput;
        }
        if (Label != DICE_ANDROID_CONFIG_COMPONENT_INSTANCE_NAME_LABEL &&
            Label != DICE_ANDROID_CONFIG_SDV_BOOT_MODE_LABEL) {
          if (CborReadSkip (&ConfigIn) != CBOR_READ_RESULT_OK) {
            return kDiceResultInvalidInput;
          }
          continue;
        }
        if (CborReadTstr (&ConfigIn, &ValueSize, &Value) !=
                CBOR_READ_RESULT_OK) {
          return kDiceResultInvalidInput;
        }
        if (memchr (Value, '\0', ValueSize) != NULL) {
          return kDiceResultInvalidInput;
        }
        if (Label == DICE_ANDROID_CONFIG_SDV_BOOT_MODE_LABEL) {
          if (ValueSize >= SdvBootModeSize) {
            return kDiceResultInvalidInput;
          }
          CopyMem (SdvBootMode, Value, ValueSize);
          SdvBootMode[ValueSize] = '\0';
        } else {
          if (ValueSize >= ComponentInstanceNameSize) {
            return kDiceResultInvalidInput;
          }
          CopyMem (ComponentInstanceName, Value, ValueSize);
          ComponentInstanceName[ValueSize] = '\0';
        }
      }
      break;
    }
  }

  return kDiceResultOk;
}

/* API fetches BCC size from BCC service*/
static EFI_STATUS
GetRkpBCCSize (BootInfo *Info)
{
  EFI_STATUS Status = EFI_SUCCESS;
  RkpBCCInfo BccInfo = {0};
  UINT32 BccClientUID;

  // Locate QCOM_SCM_PROTOCOL.
  Status = gBS->LocateProtocol (&gQcomScmProtocolGuid, NULL,
                                (VOID **)&pQcomScmProtocol);
  if (Status != EFI_SUCCESS ||
      (pQcomScmProtocol == NULL)) {
    DEBUG ((EFI_D_ERROR,
            "GetRkpBCCSize: Locate SCM Protocol failed, Status: (0x%x)\n",
            Status));
    return Status;
  }

  if (pQcomScmProtocol->ScmGetClientEnv == NULL) {
    DEBUG ((EFI_D_ERROR, "GetRkpBCCSize: ScmGetClientEnv is NULL"));
    return EFI_NOT_FOUND;
  }

  Status = pQcomScmProtocol->ScmGetClientEnv (pQcomScmProtocol, &ClientEnvObj);
  if (Object_isERROR (Status) ||
      Object_isNull (ClientEnvObj)) {
    DEBUG ((EFI_D_ERROR,
            "GetRkpBCCSize: Failed to get Client Env, Status: (0x%x)\n",
            Status));
    goto out2;
  }

  BccClientUID = Info->HasSdvDiceEnabled ? CRkpBCCSDV_UID : CRkpBCCABL_UID;

  Status = IClientEnvOpen (ClientEnvObj, BccClientUID, &AppClientObj);
  if (Object_isERROR (Status) ||
      Object_isNull (AppClientObj)) {
    DEBUG ((EFI_D_ERROR,
            "GetRkpBCCSize: Failed to get App Client, Status: (0x%x) UID=%d\n",
            Status, BccClientUID));
    goto out2;
  }

  Status = IRkpBCC_getRkpBCCInfo (AppClientObj, &BccInfo);
  if (Object_isERROR (Status)) {
    DEBUG ((EFI_D_ERROR,
            "GetRkpBCCSize: Failed to get App Opener Object, Status: (0x%x)\n",
            Status));
    goto out1;
  }
  /* Copy the size of BCC, received from BCC service*/
  NextBccEncodedCDIsSize = BccInfo.MinimumBccBufferSize;
  return Status;

out1:
  Object_ASSIGN_NULL (AppClientObj);
out2:
  Object_ASSIGN_NULL (ClientEnvObj);

  return Status;
}

/* This API fetches RkpBCC from BCC Service*/
static EFI_STATUS
GetRkpBCC (UINT8 *bcc, size_t *bccValidSize, BootInfo *Info)
{
  EFI_STATUS Status = EFI_SUCCESS;
  Object BccNextStageSecret = Object_NULL;
  UINT32 BccClientUID;

  if (pQcomScmProtocol == NULL) {
    // Locate QCOM_SCM_PROTOCOL.
    Status = gBS->LocateProtocol (&gQcomScmProtocolGuid, NULL,
                                  (VOID **)&pQcomScmProtocol);
    if (Status != EFI_SUCCESS ||
        (pQcomScmProtocol == NULL)) {
      DEBUG ((EFI_D_ERROR,
              "GetRkpBCC: Locate SCM Protocol failed, Status: (0x%x)\n",
              Status));
      return Status;
    }
  }

  if (Object_isNull (ClientEnvObj)) {
    if (pQcomScmProtocol->ScmGetClientEnv == NULL) {
      DEBUG ((EFI_D_ERROR, "GetRkpBCC: ScmGetClientEnv is NULL"));
      return EFI_NOT_FOUND;
    }
    Status =
        pQcomScmProtocol->ScmGetClientEnv (pQcomScmProtocol, &ClientEnvObj);
    if (Object_isERROR (Status) ||
        Object_isNull (ClientEnvObj)) {
      DEBUG ((EFI_D_ERROR,
              "GetRkpBCC: Failed to get Client Env, Status: (0x%x)\n", Status));
      goto out;
    }
  }

  BccClientUID = Info->HasSdvDiceEnabled ? CRkpBCCSDV_UID : CRkpBCCABL_UID;

  if (Object_isNull (AppClientObj)) {
    Status = IClientEnvOpen (ClientEnvObj, BccClientUID, &AppClientObj);
    if (Object_isERROR (Status) ||
        Object_isNull (AppClientObj)) {
      DEBUG ((EFI_D_ERROR,
              "GetRkpBCC: Failed to get App Client, Status: (0x%x) UID=%d\n",
              Status, BccClientUID));
      goto out;
    }
  }

  /* Fetch BCC from QTEE service*/
  Status =
      IRkpBCC_getRkpFinalBCC (AppClientObj, (void *)bcc, NextBccEncodedCDIsSize,
                              bccValidSize, &BccNextStageSecret);
  if (Object_isERROR (Status)) {
    DEBUG ((EFI_D_ERROR,
            "GetRkpBCC: Failed to get App Opener Object, Status: (0x%x)\n",
            Status));
  }

  Object_ASSIGN_NULL (BccNextStageSecret);
  Object_ASSIGN_NULL (AppClientObj);
out:
  Object_ASSIGN_NULL (ClientEnvObj);

  return Status;
}

/* This API fetches DICE FRS from DevInfo*/
static EFI_STATUS
GetDICEFRS ()
{
  EFI_STATUS Status = EFI_SUCCESS;
  DeviceInfo *Devinfo = NULL;

  Devinfo = AllocateZeroPool (sizeof (DeviceInfo));
  if (Devinfo == NULL) {
    DEBUG ((EFI_D_ERROR, "Failed to allocate zero pool for device info.\n"));
    return EFI_OUT_OF_RESOURCES;
  }

  /* Read FRS from DevInfo*/
  Status =
      ReadWriteDeviceInfo (READ_CONFIG, (VOID *)Devinfo, sizeof (DeviceInfo));

  if (Status != EFI_SUCCESS) {
    DEBUG ((EFI_D_ERROR,
            "GetDICEFRS: Unable to Read Device Info:"
            " %r\n",
            Status));
    goto out;
  }

  /* Check if DICE FRS is not Generated*/
  if (Devinfo->Dice_frs_len == 0) {
    /* Generate FRS and maintain copy in DevInfo*/
    Status = GenerateDICEFRS (Devinfo);
    if (Status != EFI_SUCCESS) {
      DEBUG ((EFI_D_ERROR, "Unable to Generate DICEFRS: %r\n", Status));
      goto out;
    }
  }

  // Copy DICE FRS (Factory Reset Sequence)
  memcpy (BccRoot.Frs, Devinfo->Dice_frs, DICE_HIDDEN_SIZE);

out:
  if (Devinfo) {
    FreePool (Devinfo);
    Devinfo = NULL;
  }
  return Status;
}

/* This API is called when HW backed BCC is not supported.
 * It returns BCC artifacts in the handover format.
 */
DiceResult
#ifndef USE_DUMMY_BCC
GetSWBccArtifacts (UINT8 *FinalEncodedBccArtifacts,
                   size_t BccArtifactsBufferSize,
                   size_t *BccArtifactsValidSize,
                   BootInfo *Info,
                   BccParams_t BccParamsRecvdFromAVB)
#else
GetSWBccArtifacts (UINT8 *FinalEncodedBccArtifacts,
                   size_t BccArtifactsBufferSize,
                   size_t *BccArtifactsValidSize,
                   BootInfo *Info)
#endif
{
  UINT8 UdsPrivateKeySeed[DICE_PRIVATE_KEY_SEED_SIZE] = {0};
  UINT8 UdsPrivateKey[DICE_PRIVATE_KEY_BUFFER_SIZE] = {0};
  UINT8 BccEncodedConfigDesc[BCC_CONFIG_DESCRIPTOR_TOTAL_SIZE] = {0};
  UINT8 NextBccEncodedCDIs[BCC_ARTIFACTS_WO_BCC_TOTAL_SIZE] = {0};
  size_t BccEncodedConfigDescValidSize = 0;
  size_t NextBccEncodedCDIsValidSize = 0;
  DiceInputValues BccInputValues = {{0}};
  struct CborOut Out = {NULL, 0, 0};
  DiceResult Result = kDiceResultOk;

#ifdef USE_DUMMY_BCC
  // Fill some hard code values here for now. AVB team has to provide
  // the real values.
  BccParams_t BccParamsRecvdFromAVB = {{0}};

  if (Info->HasSdvDiceEnabled) {
    if (Info->SdvDiceLeaf)
      memcpy ((void *)BccParamsRecvdFromAVB.ChildImage.ComponentName, "GVM", 3);
    else
      memcpy ((void *)BccParamsRecvdFromAVB.ChildImage.ComponentName, "PVM", 3);
  } else {
    memcpy ((void *)BccParamsRecvdFromAVB.ChildImage.ComponentName, "pvmfw", 5);
  }
#endif

  assert (FinalEncodedBccArtifacts);
  assert (BccArtifactsValidSize);
  assert (BccArtifactsBufferSize >= BCC_ARTIFACTS_WITH_BCC_TOTAL_SIZE);

  //---------------------------------------------------------------------
  // Populate BCC Root Data Structure with parameters received from AVB
  //---------------------------------------------------------------------

  // Clear BCC Root State datastructure
  SetMem (&BccRoot, sizeof (BccRoot), 0);

  // Copy UDS (Unique Device Secret) received from AVB
  memcpy (BccRoot.Uds, BccParamsRecvdFromAVB.Uds, DICE_CDI_SIZE);

  // Copy FRS (Factory Reset Sequence) from DevInfo
  EFI_STATUS Status = GetDICEFRS ();
  if (Status != EFI_SUCCESS) {
    DEBUG ((EFI_D_ERROR, "Failed to Fetch FRS: %r\n", Status));
    return kDiceResultInvalidInput;
  }

  // Copy code hash received from AVB
  memcpy (BccRoot.ChildImage.CodeHash,
          BccParamsRecvdFromAVB.ChildImage.CodeHash, DICE_HIDDEN_SIZE);

  // Copy authority hash received from AVB
  memcpy (BccRoot.ChildImage.AuthorityHash,
          BccParamsRecvdFromAVB.ChildImage.AuthorityHash, DICE_HIDDEN_SIZE);

  // Update image component name
  BccRoot.ChildImage.BccCfgDesc.component_name =
      BccParamsRecvdFromAVB.ChildImage.ComponentName;

  // Copy image component version received from AVB
  BccRoot.ChildImage.BccCfgDesc.component_version =
      BccParamsRecvdFromAVB.ChildImage.ComponentVersion;

  // Copy device mode received from AVB
  BccRoot.Mode = BccParamsRecvdFromAVB.Mode;

  if (Info->HasSdvDiceEnabled && Info->SdvDiceLeaf) {
    if (GetSdvBootModeAndComponentInstanceNameFromHandover (
            FinalEncodedBccArtifacts, *BccArtifactsValidSize,
            BccParamsRecvdFromAVB.ChildImage.SdvBootMode,
            sizeof (BccParamsRecvdFromAVB.ChildImage.SdvBootMode),
            BccParamsRecvdFromAVB.ChildImage.ComponentInstanceName,
            sizeof (BccParamsRecvdFromAVB.ChildImage.ComponentInstanceName)) !=
        kDiceResultOk) {
      DEBUG ((EFI_D_ERROR, "Failed to parse input SDV DICE fields\n"));
    }
  }

  // Finally select Config Descriptor fields to include in BCC input
  BccRoot.ChildImage.BccCfgDesc.configs =
      DICE_ANDROID_CONFIG_COMPONENT_NAME |
      DICE_ANDROID_CONFIG_SECURITY_VERSION |
      DICE_ANDROID_CONFIG_COMPONENT_VERSION | DICE_ANDROID_CONFIG_RKP_VM_MARKER;

  if (Info->HasSdvDiceEnabled && Info->SdvDiceLeaf) {

    BccRoot.ChildImage.BccCfgDesc.component_instance_name = BccParamsRecvdFromAVB.ChildImage.ComponentInstanceName;

    BccRoot.ChildImage.BccCfgDesc.verified_boot_state = BccParamsRecvdFromAVB.ChildImage.VerifiedBootState;

    BccRoot.ChildImage.BccCfgDesc.build_fingerprint = BccParamsRecvdFromAVB.ChildImage.BuildFingerprint;

    BccRoot.ChildImage.BccCfgDesc.sdv_boot_mode = BccParamsRecvdFromAVB.ChildImage.SdvBootMode;

    BccRoot.ChildImage.BccCfgDesc.security_version = BccParamsRecvdFromAVB.ChildImage.SecurityVersion;

    BccRoot.ChildImage.BccCfgDesc.boot_security_version = BccParamsRecvdFromAVB.ChildImage.BootSecurityVersion;

    BccRoot.ChildImage.BccCfgDesc.vendor_security_version = BccParamsRecvdFromAVB.ChildImage.VendorSecurityVersion;

    BccRoot.ChildImage.BccCfgDesc.product_security_version = BccParamsRecvdFromAVB.ChildImage.ProductSecurityVersion;

    BccRoot.ChildImage.BccCfgDesc.system_ext_security_version = BccParamsRecvdFromAVB.ChildImage.SystemExtSecurityVersion;

    BccRoot.ChildImage.BccCfgDesc.component_version = BccParamsRecvdFromAVB.ChildImage.ComponentVersion;

    BccRoot.ChildImage.BccCfgDesc.configs |=
	  DICE_ANDROID_CONFIG_COMPONENT_INSTANCE_NAME |
	  DICE_ANDROID_CONFIG_VERIFIED_BOOT_STATE |
	  DICE_ANDROID_CONFIG_BUILD_FINGERPRINT |
	  DICE_ANDROID_CONFIG_SYSTEM_EXT_SECURITY_VERSION |
	  DICE_ANDROID_CONFIG_PRODUCT_SECURITY_VERSION |
	  DICE_ANDROID_CONFIG_VENDOR_SECURITY_VERSION |
	  DICE_ANDROID_CONFIG_BOOT_SECURITY_VERSION |
	  DICE_ANDROID_CONFIG_SDV_BOOT_MODE;
  }

  //---------------------------------------------------------------------
  //                  Derive Private Key Seed from UDS
  //---------------------------------------------------------------------
  Result = DiceDeriveCdiPrivateKeySeed (NULL, BccRoot.Uds, UdsPrivateKeySeed);
  if (Result != kDiceResultOk) {
    DEBUG ((EFI_D_ERROR, "Failed to derive a seed for Uds key pair.\n"));
    return Result;
  }

  //---------------------------------------------------------------------
  //                       Derive UDS Key Pair
  //---------------------------------------------------------------------

  /* UDS public key is kept in root to construct the certificate
   * chain for the child nodes. UDS private key is derived in every
   * DICE operation which uses it.
   */
  Result =
      DiceKeypairFromSeed (NULL, kDicePrincipalAuthority, UdsPrivateKeySeed,
                           BccRoot.UdsPubKey, UdsPrivateKey);
  if (Result != kDiceResultOk) {
    DEBUG ((EFI_D_ERROR, "Failed to derive Uds key pair.\n"));
    return Result;
  }

  //---------------------------------------------------------------------
  //           CBOR Encode BCC Config Descriptor Parameters
  //---------------------------------------------------------------------
  Result = DiceAndroidFormatConfigDescriptor (
      &(BccRoot.ChildImage.BccCfgDesc), sizeof (BccEncodedConfigDesc),
      BccEncodedConfigDesc, &BccEncodedConfigDescValidSize);
  if (Result != kDiceResultOk) {
    DEBUG ((EFI_D_ERROR, "Failed to format config descriptor : %d\n", Result));
    return Result;
  }

  //---------------------------------------------------------------------
  //                  Initialize the DICE input values
  //---------------------------------------------------------------------
  // Initialize code hash
  memcpy (BccInputValues.code_hash, BccRoot.ChildImage.CodeHash,
          sizeof (BccRoot.ChildImage.CodeHash));

  // Initialize authority hash
  memcpy (BccInputValues.authority_hash, BccRoot.ChildImage.AuthorityHash,
          sizeof (BccRoot.ChildImage.AuthorityHash));

  // Initialize Factory reset secret being used
  memcpy (BccInputValues.hidden, BccRoot.Frs, sizeof (BccRoot.Frs));

  BccInputValues.config_type = kDiceConfigTypeDescriptor;
  BccInputValues.config_descriptor = BccEncodedConfigDesc;
  BccInputValues.config_descriptor_size = BccEncodedConfigDescValidSize;
  BccInputValues.mode = BccRoot.Mode;

#ifndef USE_RKP_ALIGNED_UDS_DERIVATION
  //---------------------------------------------------------------------
  // Non-degenerate DICE: derive NextCDIAttest from UDS + BccInputValues
  //---------------------------------------------------------------------
  BCCArtifacts_t BccCDIsOnly = {{0}};
  Result =
      DiceMainFlow (NULL, BccRoot.Uds, BccRoot.Uds, &BccInputValues, 0, NULL,
                    NULL, BccCDIsOnly.NextCDIAttest, BccCDIsOnly.NextCDISeal);
  if (Result != kDiceResultOk) {
    DEBUG ((EFI_D_ERROR, "Failed to derive DICE CDIs : %d\n", Result));
    return Result;
  }

#endif
  //---------------------------------------------------------------------
  // CBOR Encode Dice Artifacts (Without BCC) CDI-Attest/CDI-Sealing
  //---------------------------------------------------------------------
  CborOutInit (NextBccEncodedCDIs, BCC_ARTIFACTS_WO_BCC_TOTAL_SIZE, &Out);

  CborWriteMap (2, &Out);

  CborWriteInt (KCdiAttestLabel, &Out);
#ifdef USE_RKP_ALIGNED_UDS_DERIVATION
  CborWriteBstr (DICE_CDI_SIZE, BccRoot.Uds, &Out);  /* degenerate: UDS as CDI_Attest */
#else
  CborWriteBstr (DICE_CDI_SIZE, BccCDIsOnly.NextCDIAttest, &Out);
#endif

  CborWriteInt (KCdiSealLabel, &Out);
#ifdef USE_RKP_ALIGNED_UDS_DERIVATION
  CborWriteBstr (DICE_CDI_SIZE, BccRoot.Uds, &Out);  /* degenerate: UDS as CDI_Seal */
#else
  CborWriteBstr (DICE_CDI_SIZE, BccCDIsOnly.NextCDISeal, &Out);
#endif

  assert (!CborOutOverflowed (&Out));
  NextBccEncodedCDIsValidSize = CborOutSize (&Out);

  //---------------------------------------------------------------------
  // Generate Dice Artifacts With BCC (CDI-Attest, CDI-Sealing, BCC)
  //---------------------------------------------------------------------
  Result = DiceAndroidHandoverMainFlow (
      NULL /*context=*/, NextBccEncodedCDIs, NextBccEncodedCDIsValidSize,
      &BccInputValues, BccArtifactsBufferSize, FinalEncodedBccArtifacts,
      BccArtifactsValidSize);

  return Result;
}

/* This API is called when HW backed BCC is supported.
 * It returns BCC artifacts in the handover format.
 */
DiceResult
#ifndef USE_DUMMY_BCC
GetHWBccArtifacts (UINT8 *FinalEncodedBccArtifacts,
                   size_t BccArtifactsBufferSize,
                   size_t *BccArtifactsValidSize,
                   BootInfo *Info,
                   BccParams_t BccParamsRecvdFromAVB)
#else
GetHWBccArtifacts (UINT8 *FinalEncodedBccArtifacts,
                   size_t BccArtifactsBufferSize,
                   size_t *BccArtifactsValidSize,
                   BootInfo *Info)
#endif
{

  UINT8 BccEncodedConfigDesc[BCC_CONFIG_DESCRIPTOR_TOTAL_SIZE] = {0};
  UINT8 NextBccEncodedCDIs[BCC_ARTIFACTS_WITH_BCC_TOTAL_SIZE] = {0};
  EFI_STATUS Status = EFI_SUCCESS;
  size_t BccEncodedConfigDescValidSize = 0;
  size_t NextBccEncodedCDIsValidSize = 0;
  DiceInputValues BccInputValues = {{0}};
  DiceResult Result = kDiceResultOk;

#ifdef USE_DUMMY_BCC
  // Fill some hard code values here for now. AVB team has to provide
  // the real values.
  BccParams_t BccParamsRecvdFromAVB = {{0}};
  if (Info->HasSdvDiceEnabled) {
    if (Info->SdvDiceLeaf)
        memcpy ((void *)BccParamsRecvdFromAVB.ChildImage.ComponentName, "GVM", 3);
    else
        memcpy ((void *)BccParamsRecvdFromAVB.ChildImage.ComponentName, "PVM", 3);
  } else {
    memcpy ((void *)BccParamsRecvdFromAVB.ChildImage.ComponentName, "pvmfw", 5);
  }
#endif

  assert (FinalEncodedBccArtifacts);
  assert (BccArtifactsValidSize);
  assert (BccArtifactsBufferSize >= BCC_ARTIFACTS_WITH_BCC_TOTAL_SIZE);

    if (!Info->SdvDiceLeaf) {

		/* Fetches the size of BCC from RKP BCC Service */
		Status = GetRkpBCCSize (Info);
		switch (Status) {
			case IOpener_ERROR_NOT_FOUND:
			case IOpener_ERROR_PRIVILEGE:
			case IOpener_ERROR_NOT_SUPPORTED:
			case EFI_NOT_FOUND:
				return kDiceResultNotSupported;

			default:
			if (Status != EFI_SUCCESS) {
				DEBUG ((EFI_D_ERROR, "Failed to Fetch RkpBCC: %r\n", Status));
				return kDiceResultInvalidInput;
			}
		}

		// Fetch BCC from QTEE BCC service
		Status = GetRkpBCC (NextBccEncodedCDIs, &NextBccEncodedCDIsValidSize, Info);
		if (Status != EFI_SUCCESS) {
			DEBUG ((EFI_D_ERROR, "Failed to Fetch HW RkpBCC:%r. Generate SW BCC\n",
					Status));
			return kDiceResultInvalidInput;
		}
  } else {
	memcpy(NextBccEncodedCDIs, FinalEncodedBccArtifacts, BCC_ARTIFACTS_WITH_BCC_TOTAL_SIZE);
	NextBccEncodedCDIsValidSize = *BccArtifactsValidSize;
  }

  //---------------------------------------------------------------------
  // Populate BCC Root Data Structure with parameters received from AVB
  //---------------------------------------------------------------------

  // Clear BCC Root State datastructure
  SetMem (&BccRoot, sizeof (BccRoot), 0);

  // Copy Uds (Unique Device Secret) received from AVB
  memcpy (BccRoot.Uds, BccParamsRecvdFromAVB.Uds, DICE_CDI_SIZE);

  // Copy FRS (Factory Reset Sequence) from DevInfo
  Status = GetDICEFRS ();
  if (Status != EFI_SUCCESS) {
    DEBUG ((EFI_D_ERROR, "Failed to Fetch FRS: %r\n", Status));
    return kDiceResultInvalidInput;
  }

  // Copy code hash received from AVB
  memcpy (BccRoot.ChildImage.CodeHash,
          BccParamsRecvdFromAVB.ChildImage.CodeHash, DICE_HIDDEN_SIZE);

  // Copy authority hash received from AVB
  memcpy (BccRoot.ChildImage.AuthorityHash,
          BccParamsRecvdFromAVB.ChildImage.AuthorityHash, DICE_HIDDEN_SIZE);

  // Update image component name
  BccRoot.ChildImage.BccCfgDesc.component_name =
      BccParamsRecvdFromAVB.ChildImage.ComponentName;

  // Copy image component version received from AVB
  BccRoot.ChildImage.BccCfgDesc.component_version =
      BccParamsRecvdFromAVB.ChildImage.ComponentVersion;

  // Copy device mode received from AVB
  BccRoot.Mode = BccParamsRecvdFromAVB.Mode;

  if (Info->HasSdvDiceEnabled && Info->SdvDiceLeaf) {
    if (GetSdvBootModeAndComponentInstanceNameFromHandover (
            FinalEncodedBccArtifacts, *BccArtifactsValidSize,
            BccParamsRecvdFromAVB.ChildImage.SdvBootMode,
            sizeof (BccParamsRecvdFromAVB.ChildImage.SdvBootMode),
            BccParamsRecvdFromAVB.ChildImage.ComponentInstanceName,
            sizeof (BccParamsRecvdFromAVB.ChildImage.ComponentInstanceName)) !=
        kDiceResultOk) {
      DEBUG ((EFI_D_ERROR, "Failed to parse input SDV DICE fields\n"));
    }
  }

  // Finally select Config Descriptor fields to include in BCC input
  BccRoot.ChildImage.BccCfgDesc.configs =
      DICE_ANDROID_CONFIG_COMPONENT_NAME |
      DICE_ANDROID_CONFIG_SECURITY_VERSION |
      DICE_ANDROID_CONFIG_COMPONENT_VERSION;

  if (Info->HasSdvDiceEnabled && Info->SdvDiceLeaf) {

    BccRoot.ChildImage.BccCfgDesc.component_instance_name = BccParamsRecvdFromAVB.ChildImage.ComponentInstanceName;

    BccRoot.ChildImage.BccCfgDesc.verified_boot_state = BccParamsRecvdFromAVB.ChildImage.VerifiedBootState;

    BccRoot.ChildImage.BccCfgDesc.build_fingerprint = BccParamsRecvdFromAVB.ChildImage.BuildFingerprint;

    BccRoot.ChildImage.BccCfgDesc.sdv_boot_mode = BccParamsRecvdFromAVB.ChildImage.SdvBootMode;

    BccRoot.ChildImage.BccCfgDesc.security_version = BccParamsRecvdFromAVB.ChildImage.SecurityVersion;

    BccRoot.ChildImage.BccCfgDesc.boot_security_version = BccParamsRecvdFromAVB.ChildImage.BootSecurityVersion;

    BccRoot.ChildImage.BccCfgDesc.vendor_security_version = BccParamsRecvdFromAVB.ChildImage.VendorSecurityVersion;

    BccRoot.ChildImage.BccCfgDesc.product_security_version = BccParamsRecvdFromAVB.ChildImage.ProductSecurityVersion;

    BccRoot.ChildImage.BccCfgDesc.system_ext_security_version = BccParamsRecvdFromAVB.ChildImage.SystemExtSecurityVersion;

    BccRoot.ChildImage.BccCfgDesc.component_version = BccParamsRecvdFromAVB.ChildImage.ComponentVersion;

    BccRoot.ChildImage.BccCfgDesc.configs |=
	  DICE_ANDROID_CONFIG_COMPONENT_INSTANCE_NAME |
	  DICE_ANDROID_CONFIG_VERIFIED_BOOT_STATE |
	  DICE_ANDROID_CONFIG_BUILD_FINGERPRINT |
	  DICE_ANDROID_CONFIG_SYSTEM_EXT_SECURITY_VERSION |
	  DICE_ANDROID_CONFIG_PRODUCT_SECURITY_VERSION |
	  DICE_ANDROID_CONFIG_VENDOR_SECURITY_VERSION |
	  DICE_ANDROID_CONFIG_BOOT_SECURITY_VERSION |
	  DICE_ANDROID_CONFIG_SDV_BOOT_MODE;
  } else {
    BccRoot.ChildImage.BccCfgDesc.configs |= DICE_ANDROID_CONFIG_RKP_VM_MARKER;
  }

  //---------------------------------------------------------------------
  //           CBOR Encode BCC Config Descriptor Parameters
  //---------------------------------------------------------------------
  Result = DiceAndroidFormatConfigDescriptor (
      &(BccRoot.ChildImage.BccCfgDesc), sizeof (BccEncodedConfigDesc),
      BccEncodedConfigDesc, &BccEncodedConfigDescValidSize);
  if (Result != kDiceResultOk) {
    DEBUG ((EFI_D_ERROR, "Failed to format config descriptor : %d\n", Result));
    return Result;
  }

  //---------------------------------------------------------------------
  //                  Initialize the DICE input values
  //---------------------------------------------------------------------
  // Initialize code hash
  memcpy (BccInputValues.code_hash, BccRoot.ChildImage.CodeHash,
          sizeof (BccRoot.ChildImage.CodeHash));

  // Initialize authority hash
  memcpy (BccInputValues.authority_hash, BccRoot.ChildImage.AuthorityHash,
          sizeof (BccRoot.ChildImage.AuthorityHash));

  // Initialize Factory reset secret being used
  memcpy (BccInputValues.hidden, BccRoot.Frs, sizeof (BccRoot.Frs));

  BccInputValues.config_type = kDiceConfigTypeDescriptor;
  BccInputValues.config_descriptor = BccEncodedConfigDesc;
  BccInputValues.config_descriptor_size = BccEncodedConfigDescValidSize;
  BccInputValues.mode = BccRoot.Mode;

  //---------------------------------------------------------------------
  // Generate Dice Artifacts With BCC (CDI-Attest, CDI-Sealing, BCC)
  //---------------------------------------------------------------------
  Result = DiceAndroidHandoverMainFlow (
      NULL /*context=*/, NextBccEncodedCDIs, NextBccEncodedCDIsValidSize,
      &BccInputValues, BccArtifactsBufferSize, FinalEncodedBccArtifacts,
      BccArtifactsValidSize);
  return Result;
}

/* Function that returns BCC artifacts in the handover format.*/
DiceResult
#ifndef USE_DUMMY_BCC
GetBccArtifacts (UINT8 *FinalEncodedBccArtifacts,
                 size_t BccArtifactsBufferSize,
                 size_t *BccArtifactsValidSize,
                 BootInfo *Info,
                 BccParams_t BccParamsRecvdFromAVB)
#else
GetBccArtifacts (UINT8 *FinalEncodedBccArtifacts,
                 size_t BccArtifactsBufferSize,
                 size_t *BccArtifactsValidSize,
                 BootInfo *Info)
#endif
{
  EFI_STATUS Status = EFI_SUCCESS;

  if (BccArtifactsBufferSize >= BCC_ARTIFACTS_WITH_BCC_TOTAL_SIZE) {
    /* Check to identify whether HW BCC is supported or not*/

    /* Note: This logic is subject to change, as the BCC service
     * currently provides size information only when BCC is available.
     */
#ifndef USE_DUMMY_BCC
    Status =
        GetHWBccArtifacts (FinalEncodedBccArtifacts, BccArtifactsBufferSize,
                           BccArtifactsValidSize, Info, BccParamsRecvdFromAVB);
    if (Status == kDiceResultNotSupported) {
      DEBUG ((EFI_D_ERROR, "HWBCC Failed: Not Supported, Falling Back to SWBCC\n"));
      Status =
          GetSWBccArtifacts (FinalEncodedBccArtifacts, BccArtifactsBufferSize,
                             BccArtifactsValidSize, Info, BccParamsRecvdFromAVB);
    }
#else
    Status = GetHWBccArtifacts (FinalEncodedBccArtifacts,
                                BccArtifactsBufferSize, BccArtifactsValidSize,
                                Info);
    if (Status == kDiceResultNotSupported) {
      DEBUG ((EFI_D_ERROR, "HWBCC Failed: Not Supported, Falling Back to SWBCC\n"));
      Status = GetSWBccArtifacts (FinalEncodedBccArtifacts,
                                  BccArtifactsBufferSize, BccArtifactsValidSize,
                                  Info);
    }
#endif
    if (Status != EFI_SUCCESS) {
      DEBUG ((EFI_D_ERROR, "Failed to Generate BCC: %r\n", Status));
    }
  }
  DEBUG ((EFI_D_INFO, "BCC Generation is %r\n", Status));

  return Status;
}
