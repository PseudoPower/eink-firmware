#pragma once

/** @brief 把存储卡作为 U 盘交给电脑。须先关闭所有文件；失败时卡仍在本机。 */
bool CardLend();

/** @brief 从电脑收回，插口换回串口。卡上的变化要重启后才能看到。 */
void CardTakeBack();
