# LG IMS (VoLTE) on AOSP

## How LG stock does it

Every LG firmware checked (sdm845/sm8150/sm8250, Android 9 to 13) uses LG's own
IMS client, `Ims6.apk` (`com.lge.ims`). It implements the AOSP `ImsService`
API, but the SIP stack runs on the AP (`libims.lge.so`, `libimsmmpf.lge.so`).
Voice frames go to the modem vocoder through `vendor.lge.hardware.vss_ims@1.0`.
Per-carrier policy lives in the operator partition, in
`OP/<region>/config/ims_conf.xml`.

That client cannot be reused on AOSP:

- It needs binder services that LG adds to the phone process
  (`com.android.internal.telephony.ILGImsPhoneProxy`, `ILGImsIsim`, ...).
- It needs LG system services (`LGContext`, `SoftPhoneManager`,
  `LGUiccManager`, LG GBA).
- Its native libraries link `libsurfaceflinger.so` and the private A10/A12
  C++ ABIs of `libgui`, `libaudioclient` and `libstagefright`.

The same modems also carry the Qualcomm modem IMS core. LG's ROW modem config
(`mcfg_sw/generic/*/global/row/commerci`) enables it: `IMS_enable=1`, voice
domain IMS-preferred, SMS over IMS, and a full `qp_ims_*` configuration.
LG vendor images from Android 12 on ship the matching QTI daemons
(`imsqmidaemon`, `imsdatadaemon`, `ims_rtp_daemon`). qcrild serves
`vendor.qti.hardware.radio.ims::IImsRadio` (stock VINTF: 1.5). LG never
shipped the QTI ImsService that drives them.

Carrier MBNs for KR and NA carriers set `IMS_enable=2`. This is an LG value,
not a QTI boolean, and is probably LG AP-IMS mode. Those carriers are not
expected to work through the QTI path.

## What a device tree needs

1. The QTI ImsService (`org.codeaurora.ims`, `system_ext/priv-app/ims`),
   signed with the platform key and pinned in `proprietary-files.txt`.
   Its `uses-library` dependencies are built from source:
   `ims-ext-common` + `ims_ext_common.xml`, `qti-telephony-hidl-wrapper`
   and `qti-telephony-utils` (`vendor/codeaurora/telephony`).
2. The `android.hardware.telephony.ims` feature. Without it, `PhoneFactory`
   never creates `ImsPhone` or `ImsResolver`.
3. Point `config_ims_mmtel_package` at `org.codeaurora.ims`, and set
   `config_device_volte_available` to true. `ImsManager` requires both the
   device capability and the carrier's `carrier_volte_available_bool`.
4. In the CarrierConfig `vendor.xml` overlay, do not set
   `carrier_volte_available_bool=false` in the unfiltered default block. QTI's
   template does, and it overrides AOSP's per-carrier data for every SIM.
5. Generate the stock LG carrier profiles into `vendor.xml` with
   `carrierconfig/lge_ims_carrierconfig.py`. Do not force availability with
   `persist.dbg.*_avail_ovr`.
6. sepolicy: `device/qcom/sepolicy_vndr` (legacy-um) already maps
   `org.codeaurora.ims` to `vendor_qtelephony`.

## Carrier profiles

```
hardware/lge/ims/carrierconfig/lge_ims_carrierconfig.py \
    --vendor-xml device/lge/<family>/overlay/packages/apps/CarrierConfig/res/xml/vendor.xml \
    <extracted OP partition dir(s) or ims_conf.xml>...
```

The tool maps LG's VoLTE enablement, VoLTE roaming, SMS over IMS, emergency
domain, USSD and SS domain, conference support and conference factory URI.
It keeps LG's MVNO matching: `gid` becomes a `gid1` filter, `spn` stays
`spn`, and an `imsi` prefix pattern (`x` = any digit) becomes an anchored
`imsi` regex. LG picks the first matching profile, while CarrierConfig
applies every match in order, so MVNO blocks are written in reverse LG order
after the plain MCC/MNC block. The tool stops on conflicting duplicate
profiles. VT and VoWiFi keys are not mapped, because those paths are not
integrated.

The OP partition survives a custom ROM install (`/dev/block/by-name/OP_a`),
so a device's own region data can be read back from it. vendor.xml overrides
the AOSP carrier files, so LG data dated before a carrier's VoLTE launch
can turn VoLTE off where AOSP turns it on. Check this when importing.

Tests: `python3 -m unittest discover -s hardware/lge/ims/carrierconfig`

## IMS APN

The ROW MCFG provisions modem data profile 2 with APN `ims` and profile 3
with `sos`. Networks without an `ims` APN in the AP APN database still get
the standard IMS APN that way.

LG's OP `apns.xml` has `ims` APNs for 48 networks that LineageOS's
`vendor/apn` lacks. TelephonyProvider picks one APN file and does not merge
files, so the fix belongs upstream in `vendor/apn`, not in a device tree.

## Modem config (MBN)

The QTI modem IMS core only runs when a software MBN that enables it is
active. On a G710EM, the LG ROW MBN was loaded in the modem but none was
active, so the modem published no QMI IMS services (`qrtr-lookup`: no 18 IMS
settings, 33 IMS application). qcrild then failed every IMS request
(`qmi_client_imss_send_async ... -5`).

Stock LG does two things, and the device tree must reproduce both:

1. `init.qcom.sh` copies the MBN list for the SKU, `mcfg_sw/dig_lge/<list>.txt`
   and `.dig`, over `mcfg_sw/mbn_sw.txt` in `/data/vendor/modem_config`. The
   choice depends on the product name and SKU carrier (bootloader:
   `ro.boot.vendor.lge.product.name`, `ro.boot.vendor.lge.sku_carrier`) and
   on the SKU's target operator and country. Stock reads those from the
   customization in the OP partition (`OP/<cust>/cust.prop`, customizations
   listed in `cust_path_mapping.cfg`). The device tree mounts the OP
   partition read-only at `/mnt/vendor/op_[ab]`; only the slot stock ran from
   has a file system. If its customizations lead to different lists, no list
   is used. Without the OP partition, `ro.vendor.lge.build.target_*` is used.
   The modem reads the folder through the RFS link
   `/vendor/rfs/msm/mpss/readonly/modem_config`, as the `vendor_rfs` user in
   the `system` group, so the folder belongs to `system`.
2. The LG RIL keeps the MBN from that list that fits the SIM active. The AOSP
   RIL does not. `pdc/lge_ims_pdc ensure` (service `vendor.lge_ims_pdc`, run
   at boot and when `gsm.sim.operator.numeric` changes) does it:
   - Each MBN's `MCFG_TRL` trailer lists the SIMs it is for: ICCID prefixes
     (type 4) and MCC/MNC pairs (type 6); flag 1 marks the list's default
     (ROW) MBN.
   - It picks the longest ICCID prefix match (ICCID read with QMI UIM), then
     an MCC/MNC match, then the default MBN.
   - It loads the MBN into the modem if needed, and activates it. The modem
     restarts.
   - It never replaces an active config that is not in the list. Without SIM
     data it only fills an empty selection, with the default MBN.

   `ims/pdc/test_choose.sh` checks the choice against a stock G7 firmware.

   Not done: per-slot MBNs on dual-SIM SKUs (slot 1 only), and the NT code
   that picks one customization on SKUs with several.

   Switching between MBNs does not undo the old one: EFS files that only the
   old MBN writes stay. One example is a carrier policyman policy
   (`/policyman/*.xml`). On a G7 EU (G710EM), activating ROW_TMO and then
   going back to ROW_Commercial left the modem in power save on every RAT:
   no service, emergency calls included. Only erasing modemst1/modemst2, so
   that the modem rebuilt its EFS from fsg, fixed it. The LG RIL switches
   MBNs the same way, but switching on KR/NA SKUs is untested here. Never
   activate an MBN from another SKU's list to test: use `choose`, `load`
   and `delete`. Never write an old modemst backup back: the EFS carries a
   sync counter, and the modem crash-loops on older copies.

Manual use, as root:

```
lge_ims_pdc                    # active and loaded software configs
lge_ims_pdc activate <id>      # activate a loaded config
lge_ims_pdc deactivate         # deactivate the active config
lge_ims_pdc load <mbn>         # load an MBN, not activated
lge_ims_pdc delete <id>        # delete an inactive config
```

Back up `modemst1`, `modemst2`, `fsg` and `fsc` first. Activation and
deactivation restart the modem. The selection is stored in modem EFS.
