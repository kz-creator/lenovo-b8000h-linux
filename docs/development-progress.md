# Что сделано после октябрьского снимка B8000-H

Исходный снимок `6cc0b38` от 4 октября 2026 года содержал порт Linux 7.1
с Alpine, Phosh, графикой PowerVR SGX544, Wi-Fi, звуком через динамики
и загрузкой с eMMC. Результаты ниже получены на последующих сборках
Lenovo YOGA Tablet 10 B8000-H.

## Исходники компонентов

| Компонент | Что подтверждено |
| --- | --- |
| [MediaTek VDEC](../linux-port/vdec/README.md) | 29 октября на k22 H.264 до 720p побитово совпал с FFmpeg, включая High с B-кадрами. В одном прогоне прямой эфир шёл при 25 кадрах/с без потерь. 22 ноября отдельный тест на k30 декодировал 40 кадров Baseline 320×240 с тем же результатом |
| [Bluetooth MT6628](../linux-port/drivers/mt6628/README.md#bluetooth-on-mt6628) | 8 октября на k22 подтверждены сопряжение и слышимый звук A2DP на внешней колонке. На k30 зарегистрировался `hci0` и сохранилась связь Wi-Fi. Звук A2DP на k30 ещё предстоит проверить |
| [ALSA-микрофон](../linux-port/drivers/mt6589-capture/README.md) | 9 октября на k22 проверен короткий захват с MT6589 AFE и MT6320. Одновременная работа с внутренним воспроизведением остаётся экспериментальной |

## Результаты других сборок

- **Phosh.** 15 ноября исправлен запуск GNOME Software на armv7, добавлен
  каталог AppStream, проверены zram и Cairo для GTK4. В одном замере
  запуск Firefox сократился с 30 до 17 секунд.
- **k30.** Сборка объединила k29 Haltia с нашим портом Bluetooth и
  сохранила VDEC. На планшете проверены загрузка, GPU, Wi-Fi и запись
  RAW-кадров 1280×720 с фронтальной камеры OV9760 через SENINF. Драйверы
  камеры получены из Haltia. Длительная нагрузка и suspend/resume
  остаются открытыми.

Установщик в этом репозитории рассчитан на базовую сборку Alpine/Phosh.

## Связь с Haltia и TeamYogaBlade2

- Pertin Haltia вырос из этого репозитория и выпустил собственный образ
  с ядром k29. [Haltia v2.4.0](https://github.com/haltia-de/device-lenovo-b8000h/releases/tag/v2.4.0)
- В обсуждении openpvrsgx отмечен завершённый порт SGX544 от `kz-creator`.
  [openpvrsgx #18](https://github.com/openpvrsgx-devgroup/linux_openpvrsgx/issues/18#issuecomment-6791662854)
- Настройки питания MFG SRAM и делителя MSDCPLL из ранних патчей этого
  репозитория были приняты в TeamYogaBlade2 через PR от автора Haltia.
  [MFG SRAM #86](https://github.com/TeamYogaBlade2/linux/pull/86),
  [MSDCPLL #89](https://github.com/TeamYogaBlade2/linux/pull/89)
