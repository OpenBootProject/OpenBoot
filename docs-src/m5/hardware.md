+++
title = "M5 Series hardware blocks"
summary = "Device-tree nodes of the M5 Series and which of them an OpenBoot driver binds."
status = "draft"
facts_source = "own-hw"
last_verified = "not verified"
+++


This page is generated from a sanitised copy of the device tree of a real machine and from the component table the firmware's analyzer uses (`openboot/src/devcomp.c`). It lists node names and compatible strings and a status. It lists no register addresses.

A node is **bound** when its compatible string equals a version that an existing driver accepts and the node has a readable `reg` property. That says a driver exists for the string. It does not say that the block is powered, enabled or working: the device tree has no status property. Whether a block works is on the [status page](status.md).

## T6050 (M5 Pro)

| Result | Nodes |
|---|---|
| Nodes below `/arm-io` with a compatible | 466 |
| A driver accepts the compatible (bound) | 63 |
| Version not accepted, or no readable `reg` | 7 |
| Compatible not in the component table | 396 |
| Needed blocks (aic, dart, mcc) | all present |

### Bound nodes

| Node | Compatible | Component | Accepted in |
|---|---|---|---|
| `/arm-io/aic` | `aic,3` | aic | `aic.c` |
| `/arm-io/aop-spmi0` | `aapl,spmi` | aapl-spmi | `tps6598x.c` |
| `/arm-io/dart-acio0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-acio1` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-acio2` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-ane0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-aop` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-apcie0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-apcie1` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-apciec0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-apciec1` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-apciec2` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-apr0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-apr1` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-auss0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-avd0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-ave0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-dcp` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-dcpext0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-dcpext1` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-dcpext2` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-dcpext3` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-disp0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-disp0-isoc` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-dispext0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-dispext0-isoc` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-dispext1` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-dispext1-isoc` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-dispext2` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-dispext2-isoc` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-dispext3` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-dispext3-isoc` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-isp0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-jpeg0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-mtp` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-pmp0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-scaler` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-scaler0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-scaler1` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-sep` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-sio` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-usb0` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-usb1` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/dart-usb2` | `dart,t8110` | dart | `dart.c` |
| `/arm-io/i2c0` | `i2c,t8101` | i2c | `tps6598x.c` |
| `/arm-io/i2c1` | `i2c,t8101` | i2c | `tps6598x.c` |
| `/arm-io/i2c2` | `i2c,t8101` | i2c | `tps6598x.c` |
| `/arm-io/i2c3` | `i2c,t8101` | i2c | `tps6598x.c` |
| `/arm-io/i2c4` | `i2c,t8101` | i2c | `tps6598x.c` |
| `/arm-io/i2c5` | `i2c,t8101` | i2c | `tps6598x.c` |
| `/arm-io/i2c6` | `i2c,t8101` | i2c | `tps6598x.c` |
| `/arm-io/i2c7` | `i2c,t8101` | i2c | `tps6598x.c` |
| `/arm-io/i2c8` | `i2c,t8101` | i2c | `tps6598x.c` |
| `/arm-io/nub-spmi-a0` | `aapl,spmi` | aapl-spmi | `tps6598x.c` |
| `/arm-io/nub-spmi-a0/hpm0` | `usbc,sn201202x,spmi` | usbc | `tps6598x.c` |
| `/arm-io/nub-spmi-a0/hpm1` | `usbc,sn201202x,spmi` | usbc | `tps6598x.c` |
| `/arm-io/nub-spmi-a0/hpm5` | `usbc,sn201202x,spmi` | usbc | `tps6598x.c` |
| `/arm-io/nub-spmi-a1` | `aapl,spmi` | aapl-spmi | `tps6598x.c` |
| `/arm-io/nub-spmi-a1/hpm2` | `usbc,sn201202x,spmi` | usbc | `tps6598x.c` |
| `/arm-io/nub-spmi0` | `aapl,spmi` | aapl-spmi | `tps6598x.c` |
| `/arm-io/nub-spmi2` | `aapl,spmi` | aapl-spmi | `tps6598x.c` |
| `/arm-io/nub-spmi3` | `aapl,spmi` | aapl-spmi | `tps6598x.c` |
| `/arm-io/qspi/spinor/anvram` | `nvram,nor` | nvram | `bootmac.c` |

### Nodes a driver does not accept as they are

| Node | Compatible | Component | Reason |
|---|---|---|---|
| `/arm-io/apcie0` | `apcie,t6050` | apcie | the family is known but no listed version matches |
| `/arm-io/atc-phy0` | `atc-phy,t6050` | atc-phy | the family is known but no listed version matches |
| `/arm-io/atc-phy1` | `atc-phy,t6050` | atc-phy | the family is known but no listed version matches |
| `/arm-io/atc-phy2` | `atc-phy,t6050` | atc-phy | the family is known but no listed version matches |
| `/arm-io/atc-phy3` | `atc-phy,t6050` | atc-phy | the family is known but no listed version matches |
| `/arm-io/mcc` | `mcc,t6050` | mcc | the family is known but no listed version matches |
| `/arm-io/sart-ans` | `sart,coastguard` | sart | the family is known but no listed version matches |

### Compatibles not in the analyzer's component table

First compatible of each node that no row of the component table matches, with the number of nodes. This is not a list of blocks without a driver: the analyzer looks at compatible strings only, and the code reaches much of the working hardware (the display coprocessor, the GPU, the USB controllers, the input coprocessor and others) by a fixed path instead. The last column counts the nodes whose full path appears as a string literal in `openboot/src`. A node can also be reached by a name or a relative path that this scan does not see, so an empty cell is not proof that nothing uses the node. Node names are not listed.

| Compatible | Nodes | Named by path in the code |
|---|---|---|
| `iommu-mapper` | 156 | 3 |
| `iop-nub,rtbuddy-v2` | 22 | 5 |
| `iop,ascwrap-v6` | 14 | 9 |
| `audio-dma-channel,v4p0` | 13 |  |
| `atc-dpin,t602x` | 12 | 3 |
| `admacled,t6050` | 6 |  |
| `audio-control,sn012776` | 6 |  |
| `iop-adma-stream,mca` | 6 |  |
| `admac,t6050` | 5 |  |
| `audio-data,external` | 5 |  |
| `dcp-expert-v1` | 5 |  |
| `iop,mxwrap` | 5 | 4 |
| `atc-dpphy,t602x` | 4 |  |
| `atc-dpxbar,t6050` | 4 | 4 |
| `pmu,spmi` | 4 | 1 |
| `acio,v2` | 3 | 3 |
| `admac-evolution,t6050` | 3 |  |
| `apciec,t6050` | 3 | 3 |
| `atcrt` | 3 |  |
| `gpio,t8101` | 3 | 2 |
| `iop,mxwrap-acio` | 3 | 3 |
| `iop-adma-stream,leap` | 3 |  |
| `pciec-apiodma,t6020` | 3 |  |
| `pciec-bridge` | 3 | 3 |
| `smc-charger-util` | 3 |  |
| `temperature,tmp103` | 3 |  |
| `usb-drd,t6050` | 3 | 3 |
| `admac-ec-proxy` | 2 |  |
| `apcie-bridge` | 2 | 1 |
| `dptx-aux,t8142` | 2 | 1 |
| `dptx-core,t8103` | 2 |  |
| `dptx-ufp-aux,t8142` | 2 |  |
| `iisaudio,isolated-stream-proxy` | 2 |  |
| `iop-audio,aop-service` | 2 |  |
| `iop-audio,controller` | 2 |  |
| `jpeg,t8101` | 2 |  |
| `pcie-apiodma,t6020` | 2 |  |
| `scaler,t8101` | 2 |  |
| `spi-1,spimc` | 2 |  |
| `AppleDebugCPU` | 1 |  |
| `aapl,dock-channels` | 1 | 1 |
| `aes,s8000` | 1 |  |
| `aht-hibernator` | 1 |  |
| `ane,t8132exclave` | 1 |  |
| `aod,t8101` | 1 |  |
| `apciec,t8103` | 1 |  |
| `apple-processor-trace,t6050` | 1 |  |
| `apr,n0` | 1 |  |
| `audio-control,cs42l84` | 1 |  |
| `audio-data,audio-loopback` | 1 |  |
| `audio-data,cs42l84` | 1 |  |
| `audio-data,cs42l84-input` | 1 |  |
| `audio-data,sn012776` | 1 |  |
| `avd,t8103` | 1 |  |
| `ave2` | 1 |  |
| `biosensor,mesa` | 1 |  |
| `btm` | 1 |  |
| `clpc,dummy` | 1 |  |
| `dcp-sac-controller` | 1 |  |
| `diagnostic-data,format1` | 1 |  |
| `disp0,t605x` | 1 | 1 |
| `dispext0,t605x` | 1 |  |
| `dispext1,t605x` | 1 |  |
| `dispext2,t605x` | 1 |  |
| `dispext3,t605x` | 1 |  |
| `display-crossbar,t6050` | 1 |  |
| `dispmgr` | 1 |  |
| `dockchannel,t8002` | 1 |  |
| `error-handler,t6050` | 1 | 1 |
| `event-log-handler,t8101` | 1 |  |
| `fillmore,bt` | 1 |  |
| `fpwm,s5l8920x` | 1 |  |
| `gpu,t6050` | 1 | 1 |
| `hid-transport,mux` | 1 |  |
| `iboot,boot` | 1 |  |
| `iommu-mapper,gfx` | 1 |  |
| `iop,exclave-sep-manager` | 1 |  |
| `iop,secure-rtbuddy-ioreporting` | 1 |  |
| `iop,secure-rtbuddy-proxy` | 1 |  |
| `iop-audio,client-manager-device` | 1 |  |
| `iop-audio,isolated-io-buffer-device` | 1 |  |
| `iop-audio,isolated-vt-device` | 1 |  |
| `iop-audio,lp-mic-device` | 1 |  |
| `iop-nub,sep` | 1 |  |
| `iop-sep,ascwrap-v6` | 1 | 1 |
| `isp,isp-exclave-proxy` | 1 |  |
| `isp,isp-generic-ex` | 1 | 1 |
| `mogul,a1222` | 1 |  |
| `msg-hub` | 1 |  |
| `msg-mapper` | 1 |  |
| `nfc,primary,gpio` | 1 |  |
| `nfc,primary,spmi` | 1 |  |
| `nor-flash,spi` | 1 | 1 |
| `parade,DP855` | 1 |  |
| `pmgr1,t6050` | 1 | 1 |
| `pmgrtools` | 1 |  |
| `ppm,passthrough` | 1 |  |
| `ptd,v1` | 1 |  |
| `pwm,s5l8920x` | 1 |  |
| `qspi,qspimc` | 1 | 1 |
| `secure-repair,1` | 1 |  |
| `sio-dma-controller` | 1 |  |
| `smc-pmu` | 1 |  |
| `smc-tempsensor` | 1 |  |
| `soc-tuner,t6050` | 1 |  |
| `uart-1,samsung` | 1 | 1 |
| `usb-auss,t6050` | 1 |  |
| `wdt,t8101` | 1 | 1 |
