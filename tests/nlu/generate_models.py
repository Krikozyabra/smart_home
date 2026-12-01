"""Generate the minimal WordPiece encoder fixture with the onnx package."""

from pathlib import Path

from onnx import TensorProto, helper, save


def main():
    inputs = [
        helper.make_tensor_value_info(name, TensorProto.INT64, [1, 8])
        for name in ("input_ids", "attention_mask", "token_type_ids")
    ]
    # IDs 4 and 5 provide orthogonal directions. Padding is nonzero so pooling
    # without the attention mask would make the two prototypes less distinct.
    table = helper.make_tensor(
        "table", TensorProto.FLOAT, [9, 2],
        [1, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0],
    )
    output = helper.make_tensor_value_info("last_hidden_state", TensorProto.FLOAT, [1, 8, 2])
    node = helper.make_node("Gather", ["table", "input_ids"], ["last_hidden_state"])
    graph = helper.make_graph([node], "nlu_encoder", inputs, [output], [table])
    model = helper.make_model(
        graph, ir_version=8, opset_imports=[helper.make_opsetid("", 13)],
        producer_name="smart_home_nlu_tests",
    )
    save(model, Path(__file__).with_name("encoder.onnx"))


if __name__ == "__main__":
    main()
