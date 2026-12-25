# neo
neo is a fuzzy finder inspired by fnf and supports basic colours.

# Features
- Shows the list while input is still loading
- No limit on the number or length of lines
- Keeps colours in the input
- Puts the terminal back as it was when it exits

# Usage
```
cat file | neo
echo -e "choice1\nchoice2\nchoice3" | neo
```

| Key | Action |
|---|---|
| Up, Down | move the selection |
| Left, Right | move the cursor in the query |
| Enter | print the selected line |
| Ctrl-C | quit without choosing |

# Dependencies
None

# Building
You will need to run these with elevated privilages.
```
$ make
# make install
```

# Contributions
Contributions are welcomed, feel free to open a pull request.

# License
This project is licensed under the GNU Public License v3.0. See [LICENSE](https://github.com/night0721/neo/blob/master/LICENSE) for more information.