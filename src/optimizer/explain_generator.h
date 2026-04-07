#pragma once

#include <memory>
#include <string>
#include <vector>

#include "system/sm_manager.h"

class ExplainGenerator {
   public:
    explicit ExplainGenerator(SmManager *sm_manager) : sm_manager_(sm_manager) {}

    std::string explain_sql(const std::string &sql);

   private:
    SmManager *sm_manager_;
};
