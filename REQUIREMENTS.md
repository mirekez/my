1. "my" (assistent) project is another one AI-assistent like codex or claude, written in C++
2. It should use all last generation C++ features to achieve better code
3. Assistent does not mix all available information in one chat - it works in 4 different channels and collect information into context according to current activity
3.1. control channel (top level coordination/plan storage and work context)
3.2. code channel (all code squeeze, parts and experiments, used by the model)
3.3. knowledge channel (all distilled knowledge in short points)
3.4. logs channel (large log files and results of execution)
4. In each request assistent sends very short persistent explanation of 3.1-3.4 channels and possible model actions and rule how model should encode list of actions for assistent in answer:
4.1. write (extract file from model's message by beginning / ending signalling and overwrite to particular path, can be many files)
4.2. read (read file by path and include into next context showing file path and signalling beginning / ending of file in context, can be many files)
4.3. execute (bash command encoded in message of the model, can be many commands to run)
4.4. say (text extracted from model's message and shown to user)
4.5. yield (stop loop and give control to user)
5. In each request assistent shortly explains the model that working channels are represented by folders: .work/{control,code,knowledge,logs}, and model gives name
to each file according to it's content/purpose, but precedes name with current time to order files in time easily
6. By default assistent encodes lists of last (fresh) 100 files from each of .work/{control,code,knowledge,logs} folder just to let model to know what we have
7. Save each user message, SAY and THOUGHT as a separate .md file in .work/control/ with a timestamp and a filename preview of up to 40 words, subject to the filesystem filename limit.
Send only the last user command to the model as the current task.
Include the latest ten user messages, including the current one, all intervening saved thoughts, and the latest saved assistant reply as READ results in every request.
8. Explanation to the model should say that each answer from the model should give the next intro message to same model for next loop request, if current command is not yield
9. Use current .codex/ credentials and codex's adress to MCP server to work 100% as codex access MCP for each request to the model
10. Use gpt-6.3-astra by default and allow --model NAME to select another model for the session.
