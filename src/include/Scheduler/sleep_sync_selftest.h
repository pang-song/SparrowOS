#pragma once

/*
 * sleep_sync_selftest — TEST_SYNC（boot_cfg.ymir.mode=4）合成测试入口。
 *
 * 只由 kthread_ymir 的 TEST_SYNC 分支调用；正常启动零调用。
 * 串口标记：##SYNC_READY## / ##SYNC_PASS## / ##SYNC_FAIL:<reason>##。
 */
void sleep_sync_selftest();
