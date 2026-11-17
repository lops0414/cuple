// 所有 cupel 单元测试可执行文件的统一 main（§18.4）。
import std;
import cupel.test;

int main(int argc, char** argv) { return cupel::test::run_all(argc, argv); }
