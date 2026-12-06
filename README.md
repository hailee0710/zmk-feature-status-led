# ZMK Status LED Module

This module provides LED status indicators for ZMK keyboards using gpio-leds. It displays different patterns to show the keyboard's current state:

- **Battery Level**: Blinks 1-3 times at startup depending on battery level
- **Advertising**: Blinks periodically while the keyboard is advertising
- **Connected**: Lights up briefly when a connection is established

## Installation

1. Add the module to your `zmk-config/config/west.yml` file in the `projects` section:

```yaml
manifest:
  remotes:
    - name: zmkfirmware
      url-base: https://github.com/zmkfirmware
    - name: sekigon-gonnoc
      url-base: https://github.com/sekigon-gonnoc
  projects:
    - name: zmk
      remote: zmkfirmware
      revision: main
      import: app/west.yml
    - name: zmk-feature-status-led
      remote: sekigon-gonnoc
      revision: main
  self:
    path: config
```

## Configuration

### 1. Add to your keyboard's device tree overlay

Update your keyboard's `.overlay` file to include the LED configuration and status LED node:

```dts
/ {
    // Existing keyboard config...

    // Add a LED node here if not already defined by the board
    leds {
        compatible = "gpio-leds";
        status_led: status_led {
            gpios = <&gpioX Y GPIO_ACTIVE_HIGH>; // Replace X and Y with your GPIO pin
            label = "Status LED";
        };
    };
    
    status_led_device: status_led_device {
        compatible = "zmk,status-led";
        led = <&status_led>;
    };
};
```

### 2. Enable the module in your keyboard's Kconfig file

Add the following to your keyboard's `Kconfig.defconfig`:

```kconfig
if ZMK_KEYBOARD_YOUR_KEYBOARD

config ZMK_STATUS_LED
    default y

endif
```

## Configuration Options

The module provides several configuration options that can be adjusted in your `prj.conf` file:

```
# Enable/disable specific features
# Show battery level at startup
CONFIG_ZMK_STATUS_LED_BATTERY_LEVEL=y
# Blink during advertising
CONFIG_ZMK_STATUS_LED_ADVERTISING=y
# Light on pairing
CONFIG_ZMK_STATUS_LED_CONNECTED=y
```

## Battery Level Indication

The module shows battery level at startup with the following patterns:

- **Low Battery** (0-30%): Blinks 1 time
- **Medium Battery** (31-70%): Blinks 2 times
- **High Battery** (71-100%): Blinks 3 times

## USB Power Indication

Enabled by default on nRF52 boards (`ZMK_STATUS_LED_USB_POWER=y`). The LED
reflects external power:

- **Powered**: LED shows the power indication (breathing by default), with no
  advertising blinks or connected flash interrupting it.
- **Power removed**: LED goes dark, then after a short settle delay runs the
  battery-level blink sequence once and stays off.

The VBUS state is read straight from the nRF POWER peripheral
(`POWER->USBREGSTATUS`), not from the ZMK USB stack. This matters on split
peripherals, where `CONFIG_ZMK_USB` is off and a charger-only cable never
enumerates, so `zmk_usb_is_powered()` would always report false.

The settle delay (`ZMK_STATUS_LED_USB_SETTLE_MS`, default 1500 ms) exists
because boards that mux VDDH from VBUS (e.g. nice!nano) make the ADC read
roughly 100% while charging; the battery is sampled only after VDDH falls
back to the cell voltage.

## Breathing Effect

`ZMK_STATUS_LED_BREATHING=y` (default) replaces the hard advertising blink and
the solid power indication with a cosine brightness ramp
(`ZMK_STATUS_LED_BREATH_PERIOD_MS`, default 2500 ms).

This is written against the Zephyr LED driver API, so the same code drives
either kind of node. To get a genuine smooth pulse the LED needs real
brightness control — put it in a `pwm-leds` node:

```dts
&pwm0 {
    status = "okay";
    pinctrl-0 = <&pwm0_default>;
    pinctrl-1 = <&pwm0_sleep>;
    pinctrl-names = "default", "sleep";
};

&pinctrl {
    pwm0_default: pwm0_default {
        group1 { psels = <NRF_PSEL(PWM_OUT0, 1, 2)>; };
    };
    pwm0_sleep: pwm0_sleep {
        group1 {
            psels = <NRF_PSEL(PWM_OUT0, 1, 2)>;
            low-power-enable;
        };
    };
};

/ {
    status_leds {
        compatible = "pwm-leds";
        status_led: status_led {
            pwms = <&pwm0 0 PWM_MSEC(10) PWM_POLARITY_NORMAL>;
        };
    };

    status_led_device: status_led_device {
        compatible = "zmk,status-led";
        led = <&status_led>;
    };
};
```

With plain `gpio-leds` the brightness calls are quantised to on/off, so the
breathing collapses into visible flickering. Either move the LED to
`pwm-leds`, or set `CONFIG_ZMK_STATUS_LED_BREATHING=n` to keep hard blinks.

Use a PWM period of 10 ms (100 Hz) or shorter. At 20 ms (50 Hz) the carrier
sits below the flicker fusion threshold and the LED visibly strobes instead
of pulsing.

PWM is safe to add alongside SPI peripherals on the nRF52840: PWM instances
are not part of the shared-resource (PRS) table with SPIM0/SPIM1, so a
trackball or display does not conflict.

## Note on charge completion

There is no charge-complete signal available to the firmware, so the LED
cannot react to "fully charged". The indicator only distinguishes external
power present vs absent. On nice!nano the charger's `STAT` pin drives the
onboard orange LED directly and is not routed to the MCU.

## Troubleshooting

If your LED isn't working:

1. Check that your GPIO pin is correctly specified in the device tree
2. Verify that the module is enabled in your config
3. Make sure the LED is properly connected (consider polarity and current limiting resistors)
4. Check the ZMK logs for any errors related to the status LED initialization

## License

This module is released under the MIT License.

---

# ZMK ステータスLEDモジュール

このモジュールは、ZMKキーボード用のLEDステータスインジケーターをgpio-ledsを使用して提供します。キーボードの現在の状態を示すために異なるパターンを表示します：

- **バッテリーレベル**: 起動時にバッテリーレベルに応じて1〜3回点滅します
- **アドバタイジング**: キーボードがアドバタイジング中は定期的に点滅します
- **接続完了**: 接続が確立されると短時間点灯します

## インストール方法

1. モジュールを`zmk-config/config/west.yml`ファイルの`projects`セクションに追加します：

```yaml
manifest:
  remotes:
    - name: zmkfirmware
      url-base: https://github.com/zmkfirmware
    - name: sekigon-gonnoc
      url-base: https://github.com/sekigon-gonnoc
  projects:
    - name: zmk
      remote: zmkfirmware
      revision: main
      import: app/west.yml
    - name: zmk-feature-status-led
      remote: sekigon-gonnoc
      revision: main
  self:
    path: config
```

## 設定方法

### 1. キーボードのデバイスツリーオーバーレイに追加

キーボードの`.overlay`ファイルを更新して、LED設定とステータスLEDノードを含めます：

```dts
/ {
    // Existing keyboard config...

    // Add a LED node here if not already defined by the board
    leds {
        compatible = "gpio-leds";
        status_led: status_led {
            gpios = <&gpioX Y GPIO_ACTIVE_HIGH>; // Replace X and Y with your GPIO pin
            label = "Status LED";
        };
    };
    
    status_led_device: status_led_device {
        compatible = "zmk,status-led";
        led = <&status_led>;
    };
};
```

### 2. キーボードのKconfigファイルでモジュールを有効化

キーボードの`Kconfig.defconfig`に以下を追加します：

```kconfig
if ZMK_KEYBOARD_YOUR_KEYBOARD

config ZMK_STATUS_LED
    default y

endif
```

## 設定オプション

このモジュールは、`prj.conf`ファイルで調整できるいくつかの設定オプションを提供します：

```
# 特定の機能の有効化/無効化
# 起動時にバッテリーレベルを表示
CONFIG_ZMK_STATUS_LED_BATTERY_LEVEL=y
# アドバタイジング中に点滅
CONFIG_ZMK_STATUS_LED_ADVERTISING=y
# ペアリング時に点灯
CONFIG_ZMK_STATUS_LED_CONNECTED=y
```

## バッテリーレベル表示

モジュールは起動時に以下のパターンでバッテリーレベルを表示します：

- **バッテリー残量：低** (0-30%): 1回点滅
- **バッテリー残量：中** (31-70%): 2回点滅
- **バッテリー残量：高** (71-100%): 3回点滅

## トラブルシューティング

LEDが動作しない場合：

1. デバイスツリーでGPIOピンが正しく指定されていることを確認
2. 設定でモジュールが有効になっていることを確認
3. LEDが適切に接続されていることを確認（極性と電流制限抵抗を考慮）
4. ZMKログでステータスLEDの初期化に関連するエラーを確認

## ライセンス

このモジュールはMITライセンスの下でリリースされています。
