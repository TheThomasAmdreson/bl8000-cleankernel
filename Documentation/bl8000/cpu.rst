Запуск ядер, GICv3 и локальный таймер BL8000
=============================================

Сопоставление выполнено по ARM64 vendor.Image с SHA-256
``d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35``,
таблицам указателей, локальным symbols, factory.elf, factory.dts и
stock.config. Смещения даны от начала Image с VA 0xffffff8008080000.
Конечный адрес каждого диапазона исключён. Сопоставление с исходниками
Android Common 4.19.191 относится к рассмотренным ветвям и регистровым
операциям. Побайтовое равенство исполняемых файлов не проверялось.

Восстановленное отличие GICv3
------------------------------

В drivers/irqchip/irq-gic-v3.c для MT6877 изменены начальный маршрут
SPI и выбор маршрута при задании affinity. В irq-mtk-mt6877.c добавлены
уведомления о включении, отключении и смене состояния CPU. Заводские
параметры конфигурации находятся в stock.config на строках 2060–2061
и 5056. В конфигурации дерева они определены через MTK_GIC_EXT,
MTK_GIC_V3_EXT и MTK_GIC_TARGET_ALL с зависимостью от MACH_MT6877.

.. list-table::
   :header-rows: 1
   :widths: 23 25 52

   * - Смещение
     - Объект
     - Подтверждённое поведение
   * - 0x1ba346c–0x1ba3530
     - gic_dist_init
     - В GICD_CTLR после настройки записывается 0x13. Затем на
       0x1ba34f4–0x1ba3524 для каждого INTID от 32 до верхней границы
       дистрибьютора выполняется 64-битная запись 0x80000000 в
       GICD_IROUTER. В общей реализации начальной целью служит MPIDR
       загрузочного процессора.
   * - 0x3af94–0x3b288
     - gic_set_affinity
     - Без force требуется пересечение с cpu_online_mask, при force
       выбирается первый процессор запрошенной маски. Отклоняются номера
       CPU за пределами nr_cpu_ids и частные IRQ. Равная текущей маска
       даёт IRQ_SET_MASK_OK_NOCOPY. При числе битов больше одного в
       запрошенной маске на 0x3b144–0x3b158 пишется IRM. При одной цели
       на 0x3b170–0x3b18c записывается MPIDR с маской 0xff00ffffff.
       Сохраняются маскирование включённого IRQ и ожидание RWP.
   * - 0x1ba2d30, 0x1bf6ec8–0x1bf6f98
     - mt_gic_ext_init
     - Вызов после обычной настройки GICv3. В Image дополнительно
       отображаются два уже известных окна GIC, а через GICD_TYPER
       вычисляется последний допустимый INTID с ограничением 1019.
   * - 0xb67acc–0xb67b94, 0xb67ca8–0xb67cb0
     - irq_sw_mode_init, irq_sw_mode_support
     - Функция поддержки возвращает 1. Используется узел mediatek,mcucfg,
       регистрируются CPU PM notifier и пара CPUHP с именем
       irq_sw_mode:online и invoke=false. При регистрации бит CPU0
       принудительно не меняется.
   * - 0xb679a4–0xb67a38, 0xb67a38–0xb67acc
     - add_cpu_to_prefer_schedule_domain,
       remove_cpu_from_prefer_schedule_domain
     - CFI-переходы 0x11e549c и 0x11e5434 ведут к установке и сбросу
       бита номера CPU по MCUCFG+0xaa88. Чтение и запись одного слова
       защищены общей блокировкой.
   * - 0xb67b94–0xb67ca8
     - gic_sched_pm_notifier
     - Событие CPU_PM_ENTER сбрасывает бит текущего ядра.
       CPU_PM_EXIT устанавливает его снова.

IRM даёт аппаратуре выбор одного получателя из доступных. Отдельный
список из нескольких ядер в IROUTER этим способом не кодируется.
Для согласования с API ядра при изменении маршрута отражается маска
возможных получателей. Дополнительно учтено событие CPU_PM_ENTER_FAILED,
чтобы после отменённого входа в сон восстановить бит работающего ядра.

В factory.dts на строках 762–773 у arm,gic-v3 один регион
перераспределителей. GICD расположен по 0x0c000000 размером 0x40000,
GICR по 0x0c040000 размером 0x200000. На строках 4129–4132
mediatek,mcucfg описывает 0x0c530000 длиной 0x10000. Фактический
адрес общего слова равен 0x0c53aa88. Код проверяет корневой compatible
mediatek,MT6877, наличие и размеры ресурсов, тип контроллера и предел
восемь CPU. Отдельно отображается только это слово. Указатели GICD и
GICR не дублируются. При невозможности включить расширение сохраняется
или возвращается обычный маршрут загрузочного CPU. Отладочные дампы,
операции маскирования всех IRQ для глубокого сна и вспомогательные
функции модема в эту ветвь не добавлены.

Сопоставление запуска CPU и PSCI
--------------------------------

В factory.dts на строках 195–349 заданы шесть Cortex-A55 и два Cortex-A76.
У всех enable-method=psci. Параметр reg последовательно равен 0, 0x100,
0x200, 0x300, 0x400, 0x500, 0x600 и 0x700. Номер из имени узла вроде
cpu@100 не подменяет значение reg. На строках 662–665 указаны
arm,psci-1.0 и метод smc. Значения NR_CPUS=8 и HZ=250 заданы на
строках 369 и 378 stock.config.

.. list-table::
   :header-rows: 1
   :widths: 23 26 51

   * - Смещение
     - Участок Image
     - Сопоставление с исходниками
   * - 0x1bacf10–0x1bad0e8, 0x1bad42c–0x1bad60c
     - setup_arch, smp_build_mpidr_hash
     - В arch/arm64/kernel/setup.c сохранены вызовы инициализации PSCI,
       чтения операций загрузочного CPU, smp_init_cpus и построения
       хеша MPIDR после публикации дерева устройства.
   * - 0x1bae7f4–0x1baeb70, 0x1baeb7c–0x1baec14
     - smp_init_cpus, of_parse_and_init_cpus, smp_cpu_setup,
       smp_prepare_cpus, of_get_cpu_mpidr
     - В arch/arm64/kernel/smp.c сохраняются обработка reg по числу
       ячеек, проверка маски MPIDR, отбрасывание дублей, резервирование
       логического номера 0 для загрузочного ядра и формирование
       cpu_possible_mask и cpu_present_mask.
   * - 0x1cb1e70, 0x1bfff2c–0x1bfffac, 0x1c00104–0x1c00290,
       0xddab88–0xddac80
     - psci_of_match, psci_dt_init, psci_0_2_init, psci_probe,
       psci_0_2_set_functions, get_set_conduit_method
     - Запись arm,psci-1.0 ведёт через таблицу CFI к psci_0_2_init.
       В drivers/firmware/psci.c выбранный по DT SMC вызывает стандартные
       функции PSCI. Проверяются обнаруженная версия и поддержка функций.
       Реальная версия прошивки по одному DT неизвестна.
   * - 0x1983068, 0x1badab0–0x1badb48, 0x1bada70–0x1badab0,
       0x18e2d8–0x18e380
     - cpu_psci_ops, cpu_read_ops, cpu_psci_cpu_prepare, cpu_psci_cpu_boot
     - Таблица операций в arch/arm64/kernel/psci.c и выбор в cpu_ops.c.
       По 0x18e318 загружается cpu_logical_map(cpu), а на 0x18e324
       физический адрес secondary_entry вычисляется через kimage_voffset.
   * - 0xddadc8–0xddae70, 0xddaf6c–0xddafc8, 0x1954d50
     - psci_cpu_on, __invoke_psci_fn_smc и таблица ошибок
     - CPU_ON AArch64 вызывает SMC 0xc4000003 с MPIDR, физическим
       адресом входа и нулём. Соответствие кодов ошибок проверено
       по десяти значениям таблицы для диапазона от -9 до 0.
   * - 0x1bba5e4–0x1bba6ec, 0x194220–0x194434
     - smp_init и __cpu_up
     - Подготовка стека idle, task и статуса secondary_data, сброс
       24 байт из кэша, вызов cpu_boot и ожидание cpu_running в течение
       250 тиков, что равно 1000 мс при HZ=250.
   * - 0x11c61e0–0x11c6234, 0x194434–0x1945a8
     - secondary_entry, secondary_startup, __secondary_switched,
       secondary_start_kernel
     - В arch/arm64/kernel/head.S и smp.c сохранены включение MMU,
       установка VBAR_EL1, стека и SP_EL0, снятие idmap и проверка
       локальных возможностей. Вызов notify_cpu_starting предшествует
       обновлению cpu_online_mask, complete и переходу в cpu_startup_entry.

В этих путях существенного отличия для данного DT не обнаружено.
Общие реализации в arch/arm64 и drivers/firmware/psci.c оставлены
без изменений. Провайдер PSCI инициализирует в том числе системные
обработчики перезапуска и выключения. Последующие действия PMIC
рассмотрены в pmic.rst.

Локальные IRQ и таймер
----------------------

.. list-table::
   :header-rows: 1
   :widths: 23 27 50

   * - Смещение
     - Участок Image
     - Подтверждённая логика
   * - 0x1bac8c8–0x1baca0c, 0x1cb6800, 0x1ba2afc–0x1ba30b4
     - init_IRQ, запись arm,gic-v3, gicv3_of_init и gic_init_bases
     - Вызов of_irq_init, получение обоих окон, проверка версии,
       создание домена IRQ, установка обработчика, SGI и CPUHP.
       Для arm,gic-v3 использованы функции с ранними смещениями.
       Одноимённые реализации GICv2 в Image не выбраны.
   * - 0x39f38–0x3a14c, 0x3a514–0x3a83c
     - gic_starting_cpu, gic_cpu_init, gic_cpu_sys_reg_init,
       __gic_populate_rdist
     - Связь GICR с MPIDR через старшую половину GICR_TYPER,
       разблокирование перераспределителя, настройка CPU-интерфейса
       через ICC_SRE_EL1, ICC_PMR_EL1=0xf0, BPR1, EOI и IGRPEN1.
   * - 0x3a9a8–0x3abd4, 0x3ac3c–0x3ad84, 0x3b288–0x3b304
     - gic_irq_domain_alloc, gic_irq_domain_translate, gic_set_type
     - Для DT SPI добавляется 32, для PPI — 16. Номера 16–31
       обслуживаются через handle_percpu_devid_irq и IRQ_NOAUTOEN.
       У SPI сохранены handle_fasteoi_irq и флаг IRQD_SINGLE_TARGET.
   * - 0x1000–0x11bc, 0x39e00–0x39f38, 0x194c40–0x194f94
     - gic_handle_irq, gic_raise_softirq, handle_IPI
     - Межъядерные прерывания 0–15 передаются через ICC_SGI1R_EL1.
       Таргеты группируются по MPIDR с маской младших четырёх бит.
       Приёмник разделяет SGI, доменные IRQ и специальный номер 1023.
   * - 0x1bad770–0x1bad7f4, 0x1cb65a8, 0x1c00d74–0x1c00ed0,
       0xddbac8–0xddbb38
     - time_init, запись arm,armv8-timer, arch_timer_of_init,
       arch_timer_of_configure_rate
     - В arch/arm64/kernel/time.c вызываются of_clk_init, timer_probe
       и резервная широковещательная служба hrtimer. В arm_arch_timer.c
       значение clock-frequency переопределяет частоту из CNTFRQ_EL0.
   * - 0x1c010cc–0x1c01298, 0xddc5c4–0xddc7fc, 0xddc9c0–0xddcb68
     - arch_timer_register, arch_timer_starting_cpu, __arch_timer_setup
     - IRQ на каждом CPU, обработчик CPUHP, режим ONESHOT, рейтинг 450,
       нижний предел 15, верхний 0x7fffffff. Включение локального IRQ
       после проверки типа уровня.
   * - 0xddc4bc–0xddc5c4, 0xddcb80–0xddcc34, 0xddcc4c–0xddcd00
     - Обработчики и установка следующего события
     - Для CNTV или CNTP маскируется сработавшее прерывание,
       вызывается event_handler. Следующий интервал пишется в TVAL,
       затем обновляются управляющие биты CTL.
   * - 0x1c012f4–0x1c013f0, 0x1c0142c–0x1c01528
     - arch_timer_common_init, arch_counter_register
     - Выбор источника CNTVCT или CNTPCT, регистрация clocksource,
       timecounter и 56-битного sched_clock.

В factory.dts на строках 4002–4008 даны четыре PPI в порядке secure,
non-secure, virtual и hypervisor. Их номера 13, 14, 11, 10 переходят
в INTID 29, 30, 27, 26. Все четыре имеют высокий уровень. Параметр
0xc65d40 соответствует 13000000 Гц, lpj_fine при HZ=250 равен 52000.
При работе самого ядра в EL2 выбирается гипервизорный PPI. Без доступного
EL2 при наличии виртуального PPI выбирается он. Иначе на ARM64 выбирается
физический non-secure PPI. Реальный уровень входа по образу не установлен.
Из-за отсутствия always-on выставляется C3STOP. Драйвер
drivers/clocksource/arm_arch_timer.c оставлен без правок.

Таблицы Image на 0x1cb68c8 и 0x1cb6990 соответствуют строкам
mediatek,mt6577-sysirq и mediatek,mtk-cirq. У трёх узлов factory.dts
на строках 4123, 5013 и 5018 другой compatible mediatek,sys_cirq.
Оснований менять их привязку в стандартном irq-mtk-cirq.c нет.
Платформенный sys_timer на 0x10017000 рассматривается отдельно.
Запуск CPU, выход из сна, доставка IRQ и ход таймера на аппаратуре
не проверялись. Сборка и тесты не выполнялись.
