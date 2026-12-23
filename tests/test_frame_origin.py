import unittest

import esphome.config_validation as cv

from components.shelly_pro_3em_emu import validate_web_frame_origin


class WebFrameOriginTest(unittest.TestCase):
    def test_single_http_origin(self):
        for origin in (
            "http://homeassistant.local:8123",
            "http://192.0.2.18:8123",
            "http://ha",
        ):
            with self.subTest(origin=origin):
                self.assertEqual(validate_web_frame_origin(origin), origin)
                self.assertEqual(validate_web_frame_origin(origin.upper() + "/"), origin)

    def test_invalid_origins(self):
        for origin in (
            "", True, ["http://ha"], "ha:8123", "http://", "https://ha",
            "http://*.local", "http://ha:*", "http://user@ha", "http://ha:0",
            "http://ha:65536", "http://ha/dashboard", "http://ha?x=1",
            "http://ha#test", "http://ha http://other", "http://ha;script-src",
            "http://ha\r\nX-Test: 1", "http://ha\n", "http://999.0.0.1",
            "http://[::1]:8123", "http://ha..local", "http://ha\\other",
        ):
            with self.subTest(origin=origin):
                with self.assertRaises(cv.Invalid):
                    validate_web_frame_origin(origin)
