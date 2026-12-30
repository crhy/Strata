"""Jev-style decisions at the HTTP boundary: one typed JSON answer per context, one shared schema.

`/v1/decision` takes `contexts` (1-256 strings), `instructions` and a `schema` - either a form
(`{"fields": [{"name": ..., "type": ..., "options": [...]}]}`) or a JSON Schema - and answers every
context with one JSON object shaped by the schema.  Answers are validated, never retried: a decision
that fails is reported per context (`valid: false` with the reason), as structured output is on the
chat path.  The engine boundary yields token ids only and has no grammar decoder, so results carry
typed answers, not per-option probabilities; the shared instructions+schema prefix makes every
context after the first cheap through the engine's conversation cache, and `strata_checkpoint: false`
keeps one-shot decisions out of the conversation (#830).
"""
import json

from serve.structured import _ObjectOnly, _extract_json, jsonschema_modules

MAX_CONTEXTS = 256

_FORM_TYPES = {"string": "a string", "number": "a number", "integer": "a whole number", "boolean": "true or false"}


def plan(req):
    """The request checked and resolved once: (system prompt, contexts, per-context check data, sampling).
    A bad value raises ValueError, which the server turns into a 400 before anything is sent."""
    contexts = req.get("contexts")
    if not isinstance(contexts, list) or not contexts or any(not isinstance(c, str) for c in contexts):
        raise ValueError("contexts must be a non-empty list of strings")
    if len(contexts) > MAX_CONTEXTS:
        raise ValueError(f"contexts holds at most {MAX_CONTEXTS} strings")
    schema = req.get("schema")
    if not isinstance(schema, dict) or not schema:
        raise ValueError('schema must be an object: {"fields": [...]} or a JSON Schema')
    fields = schema.get("fields") if isinstance(schema.get("fields"), list) else None
    if fields is not None:
        if not fields:
            raise ValueError("schema.fields must be a non-empty list")
        for f in fields:
            if not isinstance(f, dict) or not isinstance(f.get("name"), str) or not f["name"]:
                raise ValueError("every field needs a name")
            kind = f.get("type", "string")
            if kind not in _FORM_TYPES:
                raise ValueError(f'field "{f["name"]}": type must be string, number, integer or boolean')
            options = f.get("options")
            if options is not None:
                if not isinstance(options, list) or not options or any(not isinstance(o, str) for o in options):
                    raise ValueError(f'field "{f["name"]}": options must be a non-empty list of strings')
                if kind != "string":
                    raise ValueError(f'field "{f["name"]}": options apply to string fields')
        validator = None
    else:
        validator, error = _validator(schema)
        if error:
            raise ValueError(error)
    instructions = req.get("instructions")
    if instructions is not None and not isinstance(instructions, str):
        raise ValueError("instructions must be a string")
    temperature = req.get("temperature", 0)
    if isinstance(temperature, bool) or not isinstance(temperature, (int, float)) or not 0.0 <= float(temperature) <= 2.0:
        raise ValueError("temperature must be a number between 0 and 2")
    max_new = req.get("max_tokens") or req.get("max_completion_tokens") or None
    if max_new is not None and (isinstance(max_new, bool) or not isinstance(max_new, int) or max_new <= 0):
        raise ValueError("max_tokens must be a positive whole number")
    return {"system": _system(instructions or "", schema, fields), "contexts": contexts, "fields": fields,
            "schema": schema, "validator": validator, "max_new": max_new,
            "sampling": {"temperature": float(temperature), "strata_checkpoint": False}}


def _validator(schema):
    """-> (validator, error).  jsonschema when installed (as on the chat path's json_schema), and without it the
    object-only check: the answer is one JSON object, and the server says so once (serve/structured.py)."""
    modules = jsonschema_modules()
    if modules is None:
        return _ObjectOnly(), None
    validators, SchemaError, Registry, NoSuchResource = modules

    def no_remote(uri):
        raise NoSuchResource(ref=uri)

    try:
        cls = validators.validator_for(schema)
        cls.check_schema(schema)
        return cls(schema, registry=Registry(retrieve=no_remote)), None
    except SchemaError as exc:
        return None, f"invalid schema: {exc.message}"


def _system(instructions, schema, fields):
    """The shared prompt prefix: the caller's instructions, then what every answer must look like."""
    if fields is not None:
        lines = []
        for f in fields:
            options = f.get("options")
            what = ("one of " + ", ".join(f'"{o}"' for o in options)) if options else _FORM_TYPES[f.get("type", "string")]
            lines.append(f'- {f["name"]}: {what}')
        directive = "Answer with exactly one JSON object and nothing else. Fields:\n" + "\n".join(lines)
    else:
        directive = ("OUTPUT FORMAT REQUIREMENT: Return exactly one JSON object matching the JSON Schema below. "
                     "No Markdown, headings, code fences, commentary, or text outside the JSON. "
                     "Use every required field, correct types, and only allowed fields.\nJSON Schema:\n" +
                     json.dumps(schema, ensure_ascii=False, allow_nan=False, separators=(",", ":")))
    return instructions.strip() + "\n\n" + directive if instructions.strip() else directive


def check(text, finish, plan):
    """One context's answer: the JSON object parsed and checked against the schema, or why it is not one."""
    if finish != "stop":
        return {"answer": None, "valid": False, "error": f"the decision was cut off (finish={finish}); raise max_tokens"}
    try:
        answer = json.loads(_extract_json(text))
    except ValueError as exc:
        return {"answer": None, "valid": False, "error": f"the model did not return valid JSON: {exc}"}
    if not isinstance(answer, dict):
        return {"answer": None, "valid": False, "error": "the answer is not a JSON object"}
    error = _form_error(answer, plan["fields"]) if plan["fields"] is not None else _schema_error(answer, plan["validator"])
    return {"answer": answer, "valid": error is None, "error": error}


def _form_error(answer, fields):
    """-> None when every field is there with the right kind (and option), else the first reason."""
    for f in fields:
        name, kind, value = f["name"], f.get("type", "string"), answer.get(f["name"])
        if f["name"] not in answer:
            return f'field "{name}" is missing'
        if kind == "string" and not isinstance(value, str):
            return f'field "{name}" must be a string'
        if kind == "boolean" and not isinstance(value, bool):
            return f'field "{name}" must be true or false'
        if kind == "number" and (isinstance(value, bool) or not isinstance(value, (int, float))):
            return f'field "{name}" must be a number'
        if kind == "integer" and (isinstance(value, bool) or not isinstance(value, int)):
            return f'field "{name}" must be a whole number'
        options = f.get("options")
        if options and value not in options:
            return f'field "{name}": {json.dumps(value)} is not one of the options'
    return None


def _schema_error(answer, validator):
    try:
        error = next(validator.iter_errors(answer), None)
    except Exception as exc:
        return f"could not validate the answer: {exc}"
    if error is None:
        return None
    path = "/" + "/".join(str(part) for part in error.absolute_path)
    return f"the answer failed the JSON Schema at {path}: {error.message}"