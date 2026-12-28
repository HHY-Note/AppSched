#pragma once

#include "../span.h"

// 探针挂载时通过 cookie 区分执行阶段。
enum stage_id { PARSE, EXECUTE, COMMIT, REDO, BINLOG, PAGE, EVENT_WAIT, STAGE_COUNT };

// 不同阶段允许相互嵌套，分别统计各自的外层调用。
struct stages {
    struct span stage[STAGE_COUNT];    // 下标与 stage_id 一致
};
