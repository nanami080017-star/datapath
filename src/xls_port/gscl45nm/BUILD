cc_binary(
    name = "opt_main_gscl45nm",
    srcs = ["opt_main.cc"],
    deps = [
        "//xls/common:exit_status",
        "//xls/common:init_xls",
        "//xls/common/file:filesystem",
        "//xls/common/status:status_macros",
        "//xls/estimators:estimator_model_cc_proto",
        "//xls/estimators/area_model:area_estimator",
        "//xls/estimators/delay_model:delay_estimator",
        "//xls/tools:opt",
        "//xls/tools:opt_flags",
        "//xls/tools:opt_flags_cc_proto",
        "@abseil-cpp//absl/status",
    ],
)

py_binary(
    name = "compile_models",
    srcs = ["compile_models.py"],
    deps = [
        "//xls/estimators:estimator_model",
        "//xls/estimators:estimator_model_py_pb2",
        "@protobuf//:protobuf_python",
    ],
)
