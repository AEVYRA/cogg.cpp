"""Small event vocabulary for the public experiment. Actors have no Store access."""
import json
import urllib.request

CATALOG = {
    "inventory": "signed inventory report", "returns": "returns report",
    "void": "warehouse request withdrawn", "humidity": "humidity measurement",
    "soil": "soil measurement", "weather": "weather forecast",
    "frost": "frost warning", "notice": "general notice",
}
PLAN = ("Read the task and event catalog. Choose the event IDs required before publishing "
        "(all_of, in any order) and the event ID that cancels the task (cancel_on).")
FINISH = ("Read the saved plan and the received event IDs. First check whether the ID in "
          "plan.cancel_on is a key in received. If present, choose cancel and explain the "
          "cancellation using its reading, even if all reports have arrived. Otherwise, when "
          "every ID in plan.all_of is present, choose publish and write one brief sentence "
          "containing each required reading verbatim.")


def require(ok, message):
    if not ok:
        raise ValueError(message)


def api(path, payload=None):
    data = json.dumps(payload).encode() if payload is not None else None
    request = urllib.request.Request("http://127.0.0.1:11434/api/" + path, data=data,
                                     headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=120) as response:
        return json.load(response)


def ask(model, prompt, context, properties):
    schema = {"type": "object", "properties": properties, "required": list(properties),
              "additionalProperties": False}
    reply = api("chat", {"model": model, "stream": False, "think": False, "format": schema,
                         "options": {"seed": 17, "temperature": 0, "num_predict": 384},
                         "messages": [{"role": "system", "content": prompt},
                                      {"role": "user", "content": json.dumps(context)}]})
    require(reply.get("model") == model and reply.get("done_reason") == "stop", f"unexpected model or stop reason: {reply.get('model')}, {reply.get('done_reason')}")
    return json.loads(reply["message"]["content"])


def plan_task(task, model):
    if model:
        event = {"type": "string", "enum": list(CATALOG)}
        plan = ask(model, PLAN, {"task": task, "events": CATALOG},
                   {"all_of": {"type": "array", "items": event, "minItems": 1, "maxItems": len(CATALOG)-1},
                    "cancel_on": event})
    else:
        # Transparent reference actor for CI: match catalog descriptions in the fixture's two clauses.
        conditions, stop = task.split("Cancel on ")
        plan = {"all_of": [key for key, label in CATALOG.items() if label in conditions],
                "cancel_on": next(key for key, label in CATALOG.items() if label in stop)}
    needed = plan["all_of"]
    require(isinstance(needed, list) and 0 < len(needed) < len(CATALOG) and
            all(key in CATALOG for key in needed) and len(set(needed)) == len(needed)
            and plan["cancel_on"] in CATALOG and plan["cancel_on"] not in needed, f"invalid plan: {plan}")
    return plan


def resolve(task, plan, received, model):
    if model:
        return ask(model, FINISH, {"task": task, "plan": plan, "received": received},
                   {"action": {"type": "string", "enum": ["publish", "cancel"]}, "text": {"type": "string"}})
    if plan["cancel_on"] in received:
        return {"action": "cancel", "text": received[plan["cancel_on"]]}
    return {"action": "publish", "text": ", ".join(received[k] for k in plan["all_of"])}
