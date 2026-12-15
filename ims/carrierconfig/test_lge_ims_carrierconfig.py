#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Run: python3 -m unittest discover -s hardware/lge/ims/carrierconfig

import os
import tempfile
import unittest
import xml.etree.ElementTree as ET

import lge_ims_carrierconfig as t

IMS_CONF = '''<?xml version="1.0" encoding="UTF-8"?>
<profiles version="8">
  <ims_gpri mccmnc="99901" gid="4D56FF" date="1" revision="2">
    <volte_roaming_volte_in_roaming>true</volte_roaming_volte_in_roaming>
  </ims_gpri>
  <ims_gpri mccmnc="99901" spn="Mvno &amp; Co" date="1" revision="2">
    <volte_enabled_disabled_service_enabled_ims_voice_service>false</volte_enabled_disabled_service_enabled_ims_voice_service>
  </ims_gpri>
  <ims_gpri mccmnc="99901" date="1" revision="2">
    <volte_enabled_disabled_service_enabled_ims_voice_service>true</volte_enabled_disabled_service_enabled_ims_voice_service>
    <volte_roaming_volte_in_roaming>false</volte_roaming_volte_in_roaming>
    <volte_emergency_emergency_call_method>csfb</volte_emergency_emergency_call_method>
    <volte_ussd_over_ims_ussd_over_ims>ims</volte_ussd_over_ims_ussd_over_ims>
    <volte_supp_service_domain_setting>ps</volte_supp_service_domain_setting>
    <volte_conference_conference_factory_uri>sip:conf@x.org</volte_conference_conference_factory_uri>
    <volte_sip_timer_t1>2</volte_sip_timer_t1>
  </ims_gpri>
  <ims_gpri mccmnc="99901" imsi="99901x5" date="1" revision="2">
    <volte_sms_over_ip_sms_over_ims>true</volte_sms_over_ip_sms_over_ims>
  </ims_gpri>
  <ims_gpri mccmnc="310999" date="1" revision="2">
    <volte_sip_timer_t1>2</volte_sip_timer_t1>
  </ims_gpri>
</profiles>
'''

VENDOR_XML = '''<?xml version="1.0" encoding="utf-8"?>
<carrier_config_list>
    <carrier_config>
        <boolean name="apn_expand_bool" value="true" />
    </carrier_config>
</carrier_config_list>
'''


class Test(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.conf = os.path.join(self.dir.name, 'OP', 'X', 'config', 'ims_conf.xml')
        os.makedirs(os.path.dirname(self.conf))
        with open(self.conf, 'w') as f:
            f.write(IMS_CONF)
        self.vendor = os.path.join(self.dir.name, 'vendor.xml')
        with open(self.vendor, 'w') as f:
            f.write(VENDOR_XML)

    def tearDown(self):
        self.dir.cleanup()

    def blocks(self):
        root = ET.parse(self.vendor).getroot()
        return [(c.attrib, {e.get('name'): e.get('value', e.text) for e in c})
                for c in root.findall('carrier_config')][1:]

    def test_mapping_and_order(self):
        t.main(['--vendor-xml', self.vendor, os.path.join(self.dir.name, 'OP')])
        blocks = self.blocks()
        # profile without mapped keys is dropped; plain block first, then the
        # MVNO blocks in reverse LG order so LG's first match is applied last
        self.assertEqual([b[0] for b in blocks],
                         [{'mcc': '999', 'mnc': '01'},
                          {'mcc': '999', 'mnc': '01', 'imsi': '99901.5.*'},
                          {'mcc': '999', 'mnc': '01', 'spn': 'Mvno & Co'},
                          {'mcc': '999', 'mnc': '01', 'gid1': '4D56FF'}])
        self.assertEqual(blocks[0][1], {
            'carrier_volte_available_bool': 'true',
            'imsvoice.carrier_volte_roaming_available_bool': 'false',
            'carrier_use_ims_first_for_emergency_bool': 'false',
            'carrier_ussd_method_int': '1',
            'carrier_supports_ss_over_ut_bool': 'true',
            'imsvoice.conference_factory_uri_string': 'sip:conf@x.org',
        })
        self.assertEqual(blocks[1][1], {'imssms.sms_over_ims_supported_bool': 'true'})
        self.assertEqual(blocks[2][1], {'carrier_volte_available_bool': 'false'})
        self.assertEqual(blocks[3][1], {'imsvoice.carrier_volte_roaming_available_bool': 'true'})

    def test_regenerate_is_idempotent(self):
        t.main(['--vendor-xml', self.vendor, self.conf])
        first = open(self.vendor).read()
        t.main(['--vendor-xml', self.vendor, self.conf, self.conf])
        self.assertEqual(open(self.vendor).read(), first)
        self.assertEqual(first.count(t.BEGIN), 1)

    def test_conflict_and_unknown_value(self):
        other = os.path.join(self.dir.name, 'ims_conf2.xml')
        with open(other, 'w') as f:
            f.write(IMS_CONF.replace('<volte_roaming_volte_in_roaming>false',
                                     '<volte_roaming_volte_in_roaming>true'))
        with self.assertRaises(ValueError):
            t.collect([self.conf, other])
        for bad in (('>csfb<', '>maybe<'), ('imsi="99901x5"', 'imsi="99901*"'),
                    ('gid="4D56FF"', 'gid="COOP"')):
            with open(other, 'w') as f:
                f.write(IMS_CONF.replace(*bad))
            with self.assertRaises(ValueError):
                t.collect([other])


if __name__ == '__main__':
    unittest.main()
