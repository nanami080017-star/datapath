"""Fit XLS models and evaluate them on held-out operation shapes."""
from csv import DictReader, DictWriter
from pathlib import Path
import statistics
import sys

from google.protobuf import text_format
from xls.estimators import estimator_model, estimator_model_pb2


def main(directory):
    with (directory / "samples.csv").open() as stream:
        held_out = [row for row in DictReader(stream) if row["held_out"] == "True"]
    for metric, column in (("delay", "delay_ps"), ("area", "CombArea")):
        path = directory / f"{metric}.textproto"
        proto = text_format.Parse(path.read_text(), estimator_model_pb2.EstimatorModel())
        model = estimator_model.EstimatorModel(proto)
        compiled = model.to_compiled_proto()
        (directory / f"{metric}.compiled.textproto").write_text(
            text_format.MessageToString(compiled))
        errors = []
        with (directory / f"{metric}.validation.csv").open("w") as stream:
            writer = DictWriter(stream, fieldnames=[
                "op", "result_bits", "operand_bits", "measured", "estimated", "absolute_relative_error"
            ])
            writer.writeheader()
            for row in held_out:
                shape = estimator_model_pb2.Operation(op="k" + row["op"],
                                                      bit_count=int(row["result_bits"]))
                for width in row["operand_bits"].split(":"):
                    shape.operands.add(bit_count=int(width))
                measured = float(row[column])
                estimated = model.op_model(shape.op).estimator.operation_estimation(shape)
                error = abs(estimated - measured) / measured
                errors.append(error)
                writer.writerow({key: row[key] for key in ("op", "result_bits", "operand_bits")} |
                                {"measured": measured, "estimated": estimated,
                                 "absolute_relative_error": error})
        print(f"{metric}: {len(errors)} holdout points, "
              f"median absolute relative error {statistics.median(errors):.2%}")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
